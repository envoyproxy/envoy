#include <memory>
#include <string>

#include "envoy/extensions/filters/http/oauth2/v3/oauth.pb.h"
#include "envoy/extensions/filters/http/oauth2/v3/oauth.pb.validate.h"
#include "envoy/http/async_client.h"
#include "envoy/http/message.h"

#include "source/common/common/base64.h"
#include "source/common/common/macros.h"
#include "source/common/http/message_impl.h"
#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_protos.h"
#include "source/common/secret/secret_manager_impl.h"
#include "source/common/stream_info/stream_id_provider_impl.h"
#include "source/extensions/filters/http/oauth2/filter.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/server/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Contains;
using testing::HasSubstr;
using testing::Key;
using testing::Not;
using testing::Pair;
using testing::SizeIs;
using testing::StartsWith;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Oauth2 {

using testing::_;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

static const std::string TEST_CALLBACK = "/_oauth";
static const std::string TEST_CLIENT_ID = "1";
static const std::string TEST_DEFAULT_SCOPE = "user";
static const std::string TEST_ENCODED_AUTH_SCOPES = "user%20openid%20email";
static const std::string TEST_CSRF_TOKEN =
    "00000000075bcd15.na6kru4x1pHgocSIeU/mdtHYn58Gh1bqweS4XXoiqVg=";
// {"url":"https://traffic.example.com/original_path?var1=1&var2=2","csrf_token":"${extracted}","flow_id":"${extracted}"}
static const std::string TEST_ENCODED_STATE =
    "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vb3JpZ2luYWxfcGF0aD92YXIxPTEmdmFyMj0yIiwiY3NyZl"
    "90b2tlbiI6IjAwMDAwMDAwMDc1YmNkMTUubmE2a3J1NHgxcEhnb2NTSWVVL21kdEhZbjU4R2gxYnF3ZVM0WFhvaXFWZz0i"
    "LCJmbG93X2lkIjoiMDAwMDAwMDAwNzViY2QxNSJ9";

// {"url":"https://traffic.example.com/original_path?var1=1&var2=2","csrf_token":"${extracted}"}
static const std::string TEST_ENCODED_STATE_WITHOUT_FLOW_ID =
    "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vb3JpZ2luYWxfcGF0aD92YXIxPTEmdmFyMj0yIiwiY3NyZl"
    "90b2tlbiI6IjAwMDAwMDAwMDc1YmNkMTUubmE2a3J1NHgxcEhnb2NTSWVVL21kdEhZbjU4R2gxYnF3ZVM0WFhvaXFWZz0i"
    "fQ";
static const std::string TEST_CODE_VERIFIER = "Fc1bBwAAAAAVzVsHAAAAABXNWwcAAAAAFc1bBwAAAAA";
static const std::string TEST_ENCRYPTED_CODE_VERIFIER =
    "Fc1bBwAAAAAVzVsHAAAAABjf6i_Hvf8T2dEuEhPhhDNMlp16az-0dxisL-TzJKaZjOMF8nov_pG377FHmpKcsA";
static const std::string TEST_CODE_CHALLENGE = "YRQaBq_UpkWzfr6JvtNnh7LMfmPVcIKVYdV98ugwmLY";
static const std::string TEST_ENCRYPTED_ACCESS_TOKEN =
    "Fc1bBwAAAAAVzVsHAAAAAHDCo6XWwdgw5IYsxjfymIQ"; //"access_code"
static const std::string TEST_ENCRYPTED_ID_TOKEN =
    "Fc1bBwAAAAAVzVsHAAAAAJohQ-XDfnYLdgIQ2yJfRZQ"; //"some-id-token"
static const std::string TEST_ENCRYPTED_REFRESH_TOKEN =
    "Fc1bBwAAAAAVzVsHAAAAAERBBlyQ3ASXvDHzyIRDhLwvl1w07AKhjwBz1s4wJGX8"; //"some-refresh-token"
static const std::string TEST_HMAC_SECRET = "asdf_token_secret_fdsa";

static const std::string TEST_RSA_PRIVATE_KEY_PEM =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQDOeQHCllT34E4I\n"
    "As9kEMnjVM4Lyq+m3iUh5FPw8/jAdgc4m7xqq6IuQb/1EkTQp7h9HScdJ9qY0Wsy\n"
    "TQrOgLycI2wzwkqW5wCbTi5hjSRJEwQV5AAcwI5drKe1eU7WH+4dtb+Hmins4Owq\n"
    "+SeBnlpcN+RcD8OuE63zmSgo5Nl9fXtb/XoGMYEvK63RumxviM/XZ+U9ZPR6xPYV\n"
    "JeQ122JjVlcPHgL/DOTXu5K9hl7f0POXinzMBZwDSmBlz5F4Idrguach3xiLdEFR\n"
    "zozCiWJbgYb2irpSkLjVaG2Lf2YjEyjbmkLVwDwkaFoJIqqeNNleZD4RVVWY1iDM\n"
    "H3GFpdQXAgMBAAECggEATVzx1+NUOvyEwGOtKaVQwClKewibAD9EUoqnGSWREywm\n"
    "UIOp+Z4Nyp9AOad6uWPesKJ3wWjpc1EkhVhwsCd0hFyRcmNeZ2RuycJlho/IBMln\n"
    "QnyHvj44GclTnZ+ydnDIW8F53mlZRDSSyRdKQjr/SIZ4vjX58APXreq5LXlyNJ5f\n"
    "Wk0h7Mnuy4EhMt/OxEd0VOCcB/UWhN9HIOBKniQ2LbjNIZbBgEeCpoIXS03Jd6hO\n"
    "snwfZk8i62Szq65DPQRftO6jcwvE7zDQ+4WYRx3qLHj2VOvN7Yt0NhVcHwM2LoQJ\n"
    "wGNgIrgRa87UxGCZxT+k2NjR9Pa+d3X9RI6oiERNoQKBgQDxH7iPhRQgLU47E3Jw\n"
    "88uY2OF/ycr3fHbtqaG8DizrxMOZer+WvNuUW+7ePgHWRkkT9EbVlCGGd2GezbWE\n"
    "tj3KgcrNn6kDCgDVuxQ0g7iqqGp9hhatwWZFN2yJBOJZ54Tl/O03E16o93aUDNM3\n"
    "FVCs3Bry1Am/wa1yU6sVQVQP3QKBgQDbNgJRXBYLQYA9cyr7u49BH8AkZIky5E59\n"
    "2Ocoy/57xSgqb1cCeWTIuiJhioPxFh0YclHv1d47t8g9UNtilbE5Lp6HwgV2GFja\n"
    "7QVzF9gVyv5SJT6vL3Jol5Ze1G8KIS2DVaLS5kiC6eMhZsyn5DNsw7J5rOD2er7h\n"
    "JuOQh2gugwKBgQDsCRtIEwOig/ciyWSrwVu6YgRMbaMsJUDeYcGbL1015sV6xrgp\n"
    "vPJOBriMAbMWqHL8/5EfngQ7dz2ukLxyD1vpkqiOJQ7zlKVAlAOxbIgnNvoXql0k\n"
    "9j9A3oJ2lrtlOsfTw4YK9gEh8iy3vN49+7WfoU8YCg0JE3TQh6rgAbViWQKBgBFW\n"
    "GSLUFI45VOoHNKwJ7k9pMmnuZYdX1PlQ8R8h2vNw6TdJ7OiuLxFM3zE1oi+r3wsy\n"
    "51X/ZP72DukCfwcx7X0nObRk3Me1LznJKvgqN5Wpoyld9rImH3c0HdlMFagIbbAI\n"
    "UsM5IRzxYFwg5CiW/JYqd+/1gykbFgN6bt7cRpn/AoGBAMrcDL1OTwAwHjWUGQUp\n"
    "yDJMGe13E4t1giiKIp+GxvJh+VuT1HoxiFazWF5osbkL5shGek6Pl/boIAZPjSeT\n"
    "3fk+HPoRnx8WbeFdZYjZ6Kxf/TDJUzdMIlV9P4DSSYJCXf4AdUz6uBDI/xJq37CZ\n"
    "ZNNg0dLTN88wdsU+TVn5Ef7u\n"
    "-----END PRIVATE KEY-----";

namespace {
Http::RegisterCustomInlineHeader<Http::CustomInlineHeaderRegistry::Type::RequestHeaders>
    authorization_handle(Http::CustomHeaders::get().Authorization);
}

class PEMSecretReader : public SecretReader {
public:
  explicit PEMSecretReader(std::string key_id = "") : key_id_(std::move(key_id)) {}
  const std::string& clientSecret() const override { return TEST_RSA_PRIVATE_KEY_PEM; }
  const std::string& hmacSecret() const override { return TEST_HMAC_SECRET; }
  const std::string& privateKey() const override { return TEST_RSA_PRIVATE_KEY_PEM; }
  const std::string& keyId() const override { return key_id_; }

private:
  const std::string key_id_;
};

class MockSecretReader : public SecretReader {
public:
  MockSecretReader(std::string client_secret = "asdf_client_secret_fdsa",
                   std::string hmac_secret = TEST_HMAC_SECRET, std::string key_id = "")
      : client_secret_(std::move(client_secret)), hmac_secret_(std::move(hmac_secret)),
        key_id_(std::move(key_id)) {}

  const std::string& clientSecret() const override { return client_secret_; }
  const std::string& hmacSecret() const override { return hmac_secret_; }
  const std::string& privateKey() const override { return client_secret_; }
  const std::string& keyId() const override { return key_id_; }

private:
  const std::string client_secret_;
  const std::string hmac_secret_;
  const std::string key_id_;
};

class MockOAuth2CookieValidator : public CookieValidator {
public:
  MOCK_METHOD(std::string&, username, (), (const));
  MOCK_METHOD(std::string&, token, (), (const));
  MOCK_METHOD(std::string&, idToken, (), (const));
  MOCK_METHOD(std::string&, refreshToken, (), (const));

  MOCK_METHOD(bool, canUpdateTokenByRefreshToken, (), (const));
  MOCK_METHOD(bool, isValid, (), (const));
  MOCK_METHOD(void, setParams, (const Http::RequestHeaderMap& headers, absl::string_view secret));
};

class MockOAuth2Client : public OAuth2Client {
public:
  void onSuccess(const Http::AsyncClient::Request&, Http::ResponseMessagePtr&&) override {}
  void onFailure(const Http::AsyncClient::Request&, Http::AsyncClient::FailureReason) override {}
  void setCallbacks(FilterCallbacks&) override {}
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks&) override {}
  void onBeforeFinalizeUpstreamSpan(Envoy::Tracing::Span&,
                                    const Http::ResponseHeaderMap*) override {}

  MOCK_METHOD(void, cancel, (), (override));

  MOCK_METHOD(void, asyncGetAccessToken,
              (const std::string&, const std::string&, const std::string&, const std::string&,
               const std::string&, Envoy::Extensions::HttpFilters::Oauth2::AuthType));

  MOCK_METHOD(void, asyncRefreshAccessToken,
              (const std::string&, const std::string&, const std::string&,
               Envoy::Extensions::HttpFilters::Oauth2::AuthType));

  MOCK_METHOD(void, asyncPushAuthorizationRequest,
              (const FormParams&, const std::string&, const std::string&,
               Envoy::Extensions::HttpFilters::Oauth2::AuthType));

  MOCK_METHOD(const std::string&, pushedRequestUri, (), (const, override));

  MOCK_METHOD(OAuthState, getState, (), (const, override));
};

class OAuth2Test : public testing::Test {
public:
  OAuth2Test(bool run_init = true) : request_(&cm_.thread_local_cluster_.async_client_) {
    factory_context_.server_factory_context_.cluster_manager_.initializeClusters(
        {"auth.example.com"}, {});
    if (run_init) {
      init();
    }
  }

  void init() { init(getConfig()); }

  void init(FilterConfigSharedPtr config) {
    // Set up the OAuth client.
    oauth_client_ = std::make_shared<MockOAuth2Client>();
    validator_ = std::make_shared<MockOAuth2CookieValidator>();

    config_ = config;
    ON_CALL(test_random_, random()).WillByDefault(Return(123456789));
    filter_ = std::make_shared<OAuth2Filter>(
        config_,
        [this](const FilterConfig&) -> std::shared_ptr<OAuth2Client> { return oauth_client_; },
        [this](TimeSource&, const FilterConfig&) -> std::shared_ptr<CookieValidator> {
          return validator_;
        },
        test_time_, test_random_);
    EXPECT_CALL(*oauth_client_, getState()).WillRepeatedly(Return(OAuth2Client::OAuthState::Idle));
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
    filter_->flow_id_ = "00000000075bcd15";
  }

  // Set up proto fields with standard config.
  FilterConfigSharedPtr getConfig(
      bool forward_bearer_token = true, bool use_refresh_token = false,
      ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType auth_type =
          ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
              OAuth2Config_AuthType_URL_ENCODED_BODY,
      int default_refresh_token_expires_in = 0, bool preserve_authorization_header = false,
      bool disable_id_token_set_cookie = false, bool set_cookie_domain = false,
      bool disable_access_token_set_cookie = false, bool disable_refresh_token_set_cookie = false,
      ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite bearer_samesite =
          ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
              CookieConfig_SameSite_DISABLED,
      ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite hmac_samesite =
          ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
              CookieConfig_SameSite_DISABLED,
      ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite expires_samesite =
          ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
              CookieConfig_SameSite_DISABLED,
      ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite id_token_samesite =
          ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
              CookieConfig_SameSite_DISABLED,
      ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite refresh_token_samesite =
          ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
              CookieConfig_SameSite_DISABLED,
      ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite nonce_samesite =
          ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
              CookieConfig_SameSite_DISABLED,
      ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite code_verifier_samesite =
          ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
              CookieConfig_SameSite_DISABLED,
      int csrf_token_expires_in = 0, int code_verifier_token_expires_in = 0,
      bool disable_token_encryption = false, const std::string& bearer_token_path = "",
      const std::string& hmac_path = "", const std::string& expires_path = "",
      const std::string& id_token_path = "", const std::string& refresh_token_path = "",
      const std::string& nonce_path = "", const std::string& code_verifier_path = "",
      bool bearer_partitioned = false, bool hmac_partitioned = false,
      bool expires_partitioned = false, bool id_token_partitioned = false,
      bool refresh_token_partitioned = false, bool nonce_partitioned = false,
      bool code_verifier_partitioned = false,
      bool use_access_token_expiry_for_id_token_cookie = false) {

    envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
    auto* endpoint = p.mutable_token_endpoint();
    endpoint->set_cluster("auth.example.com");
    endpoint->set_uri("auth.example.com/_oauth");
    endpoint->mutable_timeout()->set_seconds(1);
    p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
    p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
    p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
    p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
    p.set_forward_bearer_token(forward_bearer_token);
    p.set_preserve_authorization_header(preserve_authorization_header);
    p.set_disable_id_token_set_cookie(disable_id_token_set_cookie);
    p.set_disable_access_token_set_cookie(disable_access_token_set_cookie);
    p.set_disable_refresh_token_set_cookie(disable_refresh_token_set_cookie);
    p.set_stat_prefix("my_prefix");

    auto* useRefreshToken = p.mutable_use_refresh_token();
    useRefreshToken->set_value(use_refresh_token);

    if (default_refresh_token_expires_in != 0) {
      auto* refresh_token_expires_in = p.mutable_default_refresh_token_expires_in();
      refresh_token_expires_in->set_seconds(default_refresh_token_expires_in);
    }

    if (csrf_token_expires_in != 0) {
      auto* expires_in = p.mutable_csrf_token_expires_in();
      expires_in->set_seconds(csrf_token_expires_in);
    }

    if (code_verifier_token_expires_in != 0) {
      auto* expires_in = p.mutable_code_verifier_token_expires_in();
      expires_in->set_seconds(code_verifier_token_expires_in);
    }

    p.set_auth_type(auth_type);
    p.add_auth_scopes("user");
    p.add_auth_scopes("openid");
    p.add_auth_scopes("email");
    p.add_resources("oauth2-resource");
    p.add_resources("http://example.com");
    p.add_resources("https://example.com/some/path%2F..%2F/utf8\xc3\x83;foo=bar?var1=1&var2=2");
    auto* matcher = p.add_pass_through_matcher();
    matcher->set_name(":method");
    matcher->mutable_string_match()->set_exact("OPTIONS");
    auto* deny_redirect_matcher = p.add_deny_redirect_matcher();
    deny_redirect_matcher->set_name("X-Requested-With");
    deny_redirect_matcher->mutable_string_match()->set_exact("XMLHttpRequest");
    auto* allow_failed_matcher = p.add_allow_failed_matcher();
    allow_failed_matcher->set_name(":path");
    allow_failed_matcher->mutable_string_match()->set_prefix("/allowfailed");
    auto credentials = p.mutable_credentials();
    credentials->set_client_id(TEST_CLIENT_ID);
    credentials->mutable_token_secret()->set_name("secret");
    credentials->mutable_hmac_secret()->set_name("hmac");
    // Skipping setting credentials.cookie_names field should give default cookie names:
    // BearerToken, OauthHMAC, and OauthExpires.
    if (set_cookie_domain) {
      credentials->set_cookie_domain("example.com");
    }

    // Initialize CookieConfigs
    auto* cookie_configs = p.mutable_cookie_configs();

    // Bearer Token Cookie Config
    auto* bearer_config = cookie_configs->mutable_bearer_token_cookie_config();
    bearer_config->set_same_site(bearer_samesite);
    bearer_config->set_partitioned(bearer_partitioned);
    if (!bearer_token_path.empty()) {
      bearer_config->set_path(bearer_token_path);
    }

    // HMAC Cookie Config, Set value to disabled by default.
    auto* hmac_config = cookie_configs->mutable_oauth_hmac_cookie_config();
    hmac_config->set_same_site(hmac_samesite);
    hmac_config->set_partitioned(hmac_partitioned);
    if (!hmac_path.empty()) {
      hmac_config->set_path(hmac_path);
    }

    // Set value to disabled by default.
    auto* expires_config = cookie_configs->mutable_oauth_expires_cookie_config();
    expires_config->set_same_site(expires_samesite);
    expires_config->set_partitioned(expires_partitioned);
    if (!expires_path.empty()) {
      expires_config->set_path(expires_path);
    }

    // Set value to disabled by default.
    auto* id_token_config = cookie_configs->mutable_id_token_cookie_config();
    id_token_config->set_same_site(id_token_samesite);
    id_token_config->set_partitioned(id_token_partitioned);
    if (!id_token_path.empty()) {
      id_token_config->set_path(id_token_path);
    }

    // Set value to disabled by default.
    auto* refresh_token_config = cookie_configs->mutable_refresh_token_cookie_config();
    refresh_token_config->set_same_site(refresh_token_samesite);
    refresh_token_config->set_partitioned(refresh_token_partitioned);
    if (!refresh_token_path.empty()) {
      refresh_token_config->set_path(refresh_token_path);
    }

    // Set value to disabled by default.
    auto* oauth_nonce_config = cookie_configs->mutable_oauth_nonce_cookie_config();
    oauth_nonce_config->set_same_site(nonce_samesite);
    oauth_nonce_config->set_partitioned(nonce_partitioned);
    if (!nonce_path.empty()) {
      oauth_nonce_config->set_path(nonce_path);
    }

    // Set value to disabled by default.
    auto* code_verifier_config = cookie_configs->mutable_code_verifier_cookie_config();
    code_verifier_config->set_same_site(code_verifier_samesite);
    code_verifier_config->set_partitioned(code_verifier_partitioned);
    if (!code_verifier_path.empty()) {
      code_verifier_config->set_path(code_verifier_path);
    }

    p.set_disable_token_encryption(disable_token_encryption);
    p.set_use_access_token_expiry_for_id_token_cookie(use_access_token_expiry_for_id_token_cookie);

    MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

    // Create filter config.
    auto secret_reader = std::make_shared<MockSecretReader>();
    FilterConfigSharedPtr c = makeFilterConfig(p, secret_reader).value();

    return c;
  }

  // Builds a FilterConfig from `p`. Config-creation errors are returned via the StatusOr; callers
  // that expect success use `.value()`, while tests asserting on failures use EXPECT_THAT.
  absl::StatusOr<FilterConfigSharedPtr>
  makeFilterConfig(const envoy::extensions::filters::http::oauth2::v3::OAuth2Config& p,
                   std::shared_ptr<SecretReader> secret_reader) {
    absl::Status creation_status = absl::OkStatus();
    auto config = std::make_shared<FilterConfig>(p, factory_context_.server_factory_context_,
                                                 secret_reader, scope_, "test.", creation_status);
    if (!creation_status.ok()) {
      return creation_status;
    }
    return config;
  }

  // Builds a minimal valid config that forwards the ID token on the given header. When
  // `forward_bearer_token` is true the access token is also forwarded on the Authorization header.
  FilterConfigSharedPtr getConfigWithIdTokenForwarding(const std::string& id_token_header,
                                                       bool forward_bearer_token = false) {
    envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
    auto* endpoint = p.mutable_token_endpoint();
    endpoint->set_cluster("auth.example.com");
    endpoint->set_uri("auth.example.com/_oauth");
    endpoint->mutable_timeout()->set_seconds(1);
    p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
    p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
    p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
    p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
    p.set_stat_prefix("my_prefix");
    p.set_forward_bearer_token(forward_bearer_token);
    p.mutable_forward_id_token()->set_header(id_token_header);
    // Disable refresh so the OAuth-failure path is exercised directly without a refresh attempt.
    p.mutable_use_refresh_token()->set_value(false);

    // Allow requests under /allowfailed to continue upstream as unauthenticated when OAuth fails.
    auto* allow_failed_matcher = p.add_allow_failed_matcher();
    allow_failed_matcher->set_name(":path");
    allow_failed_matcher->mutable_string_match()->set_prefix("/allowfailed");

    // OPTIONS requests bypass OAuth entirely via pass-through.
    auto* pass_through_matcher = p.add_pass_through_matcher();
    pass_through_matcher->set_name(":method");
    pass_through_matcher->mutable_string_match()->set_exact("OPTIONS");

    auto credentials = p.mutable_credentials();
    credentials->set_client_id(TEST_CLIENT_ID);
    credentials->mutable_token_secret()->set_name("secret");
    credentials->mutable_hmac_secret()->set_name("hmac");

    MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

    auto secret_reader = std::make_shared<MockSecretReader>();
    return makeFilterConfig(p, secret_reader).value();
  }

  // Builds a minimal valid config whose retry_policy carries `retry_on` and three retries. Used to
  // pin down which retry conditions the OAuth server requests end up with.
  FilterConfigSharedPtr getConfigWithRetryPolicy(const std::string& retry_on) {
    envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
    auto* endpoint = p.mutable_token_endpoint();
    endpoint->set_cluster("auth.example.com");
    endpoint->set_uri("auth.example.com/_oauth");
    endpoint->mutable_timeout()->set_seconds(1);
    p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
    p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
    p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
    p.mutable_signout_path()->mutable_path()->set_exact("/_signout");

    auto* retry_policy = p.mutable_retry_policy();
    retry_policy->mutable_num_retries()->set_value(3);
    retry_policy->set_retry_on(retry_on);

    auto credentials = p.mutable_credentials();
    credentials->set_client_id(TEST_CLIENT_ID);
    credentials->mutable_token_secret()->set_name("secret");
    credentials->mutable_hmac_secret()->set_name("hmac");

    MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

    auto secret_reader = std::make_shared<MockSecretReader>();
    return makeFilterConfig(p, secret_reader).value();
  }

  // Test helpers exposing private OAuth2Filter methods. OAuth2Filter declares
  // `friend class OAuth2Test`, but `TEST_F(OAuth2Test, ...)` expands to a class
  // *derived* from OAuth2Test, and C++ friendship is not inherited — so the
  // test bodies cannot call the privates directly. These wrappers bridge that.
  //
  // We also prime `filter_->config_` here. In production it is set inside
  // resolveAndSetActiveConfig() which only runs from decodeHeaders(); the tests
  // below (DecryptTokenSameSecret, DecryptTokenDecryptionFails,
  // DecryptTokenSpuriousSuccessReturnsOriginalInput, GarbagePlaintextCookieDoesNotCrash)
  // call encryptToken/decryptToken directly without first going through
  // decodeHeaders, so without this priming they would dereference a null
  // config_ inside encryptToken/decryptToken (segfault at small offset, e.g. 0x318).
  // DecryptTokenEmpty doesn't crash because decryptToken early-returns on empty
  // input before touching config_.
  void primeActiveConfigForTest() const {
    if (filter_->config_ == nullptr) {
      filter_->resolveAndSetActiveConfig();
    }
  }
  std::string encryptTokenForTest(const std::string& token) const {
    primeActiveConfigForTest();
    return filter_->encryptToken(token);
  }
  std::string decryptTokenForTest(const std::string& ct) const {
    primeActiveConfigForTest();
    return filter_->decryptToken(ct);
  }

  // Builds a minimal config for the token cookie chunking tests.
  // max_cookie_size and max_chunks are left unset when 0.
  FilterConfigSharedPtr getChunkingConfig(bool enable_chunking,
                                          bool disable_token_encryption = true,
                                          const std::string& bearer_token_path = "",
                                          bool set_cookie_domain = false,
                                          const std::string& bearer_token_cookie_name = "",
                                          uint32_t max_cookie_size = 0, uint32_t max_chunks = 0) {
    envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
    auto* endpoint = p.mutable_token_endpoint();
    endpoint->set_cluster("auth.example.com");
    endpoint->set_uri("auth.example.com/_oauth");
    endpoint->mutable_timeout()->set_seconds(1);
    p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
    p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
    p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
    p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
    p.set_stat_prefix("my_prefix");
    p.mutable_use_refresh_token()->set_value(true);
    p.set_disable_token_encryption(disable_token_encryption);
    if (enable_chunking) {
      auto* chunking = p.mutable_token_cookie_chunking();
      if (max_cookie_size != 0) {
        chunking->mutable_max_cookie_size()->set_value(max_cookie_size);
      }
      if (max_chunks != 0) {
        chunking->mutable_max_chunks()->set_value(max_chunks);
      }
    }
    if (!bearer_token_path.empty()) {
      p.mutable_cookie_configs()->mutable_bearer_token_cookie_config()->set_path(bearer_token_path);
    }

    auto* credentials = p.mutable_credentials();
    credentials->set_client_id(TEST_CLIENT_ID);
    credentials->mutable_token_secret()->set_name("secret");
    credentials->mutable_hmac_secret()->set_name("hmac");
    if (set_cookie_domain) {
      credentials->set_cookie_domain("example.com");
    }
    if (!bearer_token_cookie_name.empty()) {
      credentials->mutable_cookie_names()->set_bearer_token(bearer_token_cookie_name);
    }

    MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());
    return makeFilterConfig(p, std::make_shared<MockSecretReader>()).value();
  }

  // Like init(), but validates cookies with the production validator instead of the mock.
  void initWithRealValidator(FilterConfigSharedPtr config) {
    init(config);
    filter_->validator_factory_ = [](TimeSource& time_source, const FilterConfig& config) {
      return std::make_shared<OAuth2CookieValidator>(time_source, config.cookieNames(),
                                                     config.cookieDomain());
    };
  }

  // Processes the request cookies as decodeHeaders() does before a token flow completes.
  void startTokenFlowForTest(Http::RequestHeaderMap& headers) {
    primeActiveConfigForTest();
    filter_->host_ = std::string(headers.getHostValue());
    filter_->request_headers_ = &headers;
    filter_->decryptAndUpdateOAuthTokenCookies(headers);
  }

  // Completes a login with the given tokens and returns the redirect response.
  Http::TestResponseHeaderMapImpl loginForTest(Http::RequestHeaderMap& request_headers,
                                               const std::string& access_token,
                                               const std::string& id_token = "") {
    startTokenFlowForTest(request_headers);
    Http::TestResponseHeaderMapImpl response;
    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
        .WillOnce(
            [&response](Http::ResponseHeaderMap& headers, bool) { response.copyFrom(headers); });
    filter_->onGetAccessTokenSuccess(access_token, id_token, "", std::chrono::seconds(600));
    return response;
  }

  static std::vector<std::string> setCookies(const Http::ResponseHeaderMap& headers) {
    std::vector<std::string> values;
    const auto entries = headers.get(Http::Headers::get().SetCookie);
    for (size_t i = 0; i < entries.size(); ++i) {
      values.emplace_back(entries[i]->value().getStringView());
    }
    return values;
  }

  // The Cookie header a browser sends after storing the response's Set-Cookie headers.
  static std::string cookieHeaderFromSetCookies(const Http::ResponseHeaderMap& headers) {
    std::vector<std::string> cookies;
    for (const std::string& set_cookie : setCookies(headers)) {
      const std::string name_value = std::vector<std::string>(absl::StrSplit(set_cookie, ';'))[0];
      if (!absl::EndsWith(name_value, "=deleted")) {
        cookies.push_back(name_value);
      }
    }
    return absl::StrJoin(cookies, "; ");
  }

  // Validates the behavior of the cookie validator.
  void expectValidCookies(const CookieNames& cookie_names, const std::string& cookie_domain) {
    // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
    test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

    const auto expires_at_s = DateUtil::nowToSeconds(test_time_.timeSystem()) + 10;

    Http::TestRequestHeaderMapImpl request_headers{
        {Http::Headers::get().Host.get(), "traffic.example.com"},
        {Http::Headers::get().Path.get(), "/anypath"},
        {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
        {Http::Headers::get().Cookie.get(),
         fmt::format("{}={}", cookie_names.oauth_expires_, expires_at_s)},
        {Http::Headers::get().Cookie.get(),
         absl::StrCat(cookie_names.bearer_token_, "=" + TEST_ENCRYPTED_ACCESS_TOKEN)},
        {Http::Headers::get().Cookie.get(),
         absl::StrCat(cookie_names.oauth_hmac_, "=oMh0+qk68Y4ya4JGQqT+Ja1Y1X58Sc8iATRxPPPG5Yc=")},
    };

    auto cookie_validator =
        std::make_shared<OAuth2CookieValidator>(test_time_, cookie_names, cookie_domain);
    EXPECT_EQ(cookie_validator->token(), "");
    EXPECT_EQ(cookie_validator->refreshToken(), "");
    cookie_validator->setParams(request_headers, TEST_HMAC_SECRET);

    EXPECT_TRUE(cookie_validator->hmacIsValid());
    EXPECT_TRUE(cookie_validator->timestampIsValid());
    EXPECT_TRUE(cookie_validator->isValid());
    EXPECT_FALSE(cookie_validator->canUpdateTokenByRefreshToken());

    // If we advance time beyond 10s the timestamp should no longer be valid.
    test_time_.advanceTimeWait(std::chrono::seconds(11));

    EXPECT_FALSE(cookie_validator->timestampIsValid());
    EXPECT_FALSE(cookie_validator->isValid());
  }

  NiceMock<Event::MockTimer>* attachmentTimeout_timer_{};
  NiceMock<Server::Configuration::MockFactoryContext> factory_context_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  NiceMock<Upstream::MockClusterManager> cm_;
  std::shared_ptr<MockOAuth2CookieValidator> validator_;
  std::shared_ptr<OAuth2Filter> filter_;
  std::shared_ptr<MockOAuth2Client> oauth_client_;
  FilterConfigSharedPtr config_;
  Http::MockAsyncClientRequest request_;
  std::deque<Http::AsyncClient::Callbacks*> callbacks_;
  Stats::IsolatedStoreImpl store_;
  Stats::Scope& scope_{*store_.rootScope()};
  Event::SimulatedTimeSystem test_time_;
  NiceMock<Random::MockRandomGenerator> test_random_;
};

// Fixture for tests that exercise the allowed_redirect_domains allow-list and the
// original_request_uri override. Skips the default init() done by OAuth2Test so each
// test can install its own config via init(getAllowedDomainsConfig(...)).
class OAuth2AllowedDomainsTest : public OAuth2Test {
public:
  OAuth2AllowedDomainsTest() : OAuth2Test(false) {}

  FilterConfigSharedPtr getAllowedDomainsConfig(
      const std::vector<std::string>& allowed_domains,
      const std::string& redirect_uri = "%REQ(:scheme)%://%REQ(:authority)%/_oauth",
      const std::string& original_request_uri = "") {
    envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;

    auto* endpoint = p.mutable_token_endpoint();
    endpoint->set_cluster("auth.example.com");
    endpoint->set_uri("auth.example.com/_oauth");
    endpoint->mutable_timeout()->set_seconds(1);

    p.set_redirect_uri(redirect_uri);
    p.set_original_request_uri(original_request_uri);
    for (const auto& domain : allowed_domains) {
      p.add_allowed_redirect_domains(domain);
    }

    p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
    p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
    p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
    p.set_forward_bearer_token(true);
    p.set_stat_prefix("my_prefix");
    p.add_auth_scopes("user");
    p.add_auth_scopes("openid");
    p.add_auth_scopes("email");
    p.add_resources("oauth2-resource");
    p.add_resources("http://example.com");
    p.add_resources("https://example.com/some/path%2F..%2F/utf8\xc3\x83;foo=bar?var1=1&var2=2");

    auto* credentials = p.mutable_credentials();
    credentials->set_client_id(TEST_CLIENT_ID);
    credentials->mutable_token_secret()->set_name("secret");
    credentials->mutable_hmac_secret()->set_name("hmac");
    p.mutable_use_refresh_token()->set_value(false);

    MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

    auto secret_reader = std::make_shared<MockSecretReader>();
    return makeFilterConfig(p, secret_reader).value();
  }
};

// Verifies that the OAuth SDSSecretReader correctly updates dynamic generic secret.
TEST_F(OAuth2Test, SdsDynamicGenericSecret) {
  NiceMock<Server::MockConfigTracker> config_tracker;
  Secret::SecretManagerImpl secret_manager{config_tracker};
  envoy::config::core::v3::ConfigSource config_source;

  NiceMock<Server::Configuration::MockTransportSocketFactoryContext> secret_context;
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  Api::ApiPtr api = Api::createApiForTest();
  NiceMock<Init::MockManager> init_manager;
  Init::TargetHandlePtr init_handle;
  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(secret_context.server_context_, localInfo()).WillRepeatedly(ReturnRef(local_info));
  EXPECT_CALL(secret_context.server_context_, api()).WillRepeatedly(ReturnRef(*api));
  EXPECT_CALL(secret_context.server_context_, mainThreadDispatcher())
      .WillRepeatedly(ReturnRef(dispatcher));
  EXPECT_CALL(secret_context, initManager()).Times(0);
  EXPECT_CALL(init_manager, add(_)).WillRepeatedly([&init_handle](const Init::Target& target) {
    init_handle = target.createHandle("test");
  });

  auto client_secret_provider = secret_manager.findOrCreateGenericSecretProvider(
      config_source, "client", secret_context.server_context_, init_manager, true);
  auto client_callback =
      secret_context.server_context_.cluster_manager_.subscription_factory_.callbacks_;
  auto token_secret_provider = secret_manager.findOrCreateGenericSecretProvider(
      config_source, "token", secret_context.server_context_, init_manager, true);
  auto token_callback =
      secret_context.server_context_.cluster_manager_.subscription_factory_.callbacks_;

  NiceMock<ThreadLocal::MockInstance> tls;
  SDSSecretReader secret_reader(std::move(client_secret_provider), std::move(token_secret_provider),
                                tls, *api, dispatcher);
  EXPECT_TRUE(secret_reader.clientSecret().empty());
  EXPECT_TRUE(secret_reader.hmacSecret().empty());

  const std::string yaml_client = R"EOF(
name: client
generic_secret:
  secret:
    inline_string: "client_test"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::Secret typed_secret;
  TestUtility::loadFromYaml(yaml_client, typed_secret);
  const auto decoded_resources_client = TestUtility::decodeResources({typed_secret});

  EXPECT_OK(client_callback->onConfigUpdate(decoded_resources_client.refvec_, ""));
  EXPECT_EQ(secret_reader.clientSecret(), "client_test");
  EXPECT_EQ(secret_reader.hmacSecret(), "");

  const std::string yaml_token = R"EOF(
name: token
generic_secret:
  secret:
    inline_string: "token_test"
)EOF";
  TestUtility::loadFromYaml(yaml_token, typed_secret);
  const auto decoded_resources_token = TestUtility::decodeResources({typed_secret});

  EXPECT_OK(token_callback->onConfigUpdate(decoded_resources_token.refvec_, ""));
  EXPECT_EQ(secret_reader.clientSecret(), "client_test");
  EXPECT_EQ(secret_reader.hmacSecret(), "token_test");

  const std::string yaml_client_recheck = R"EOF(
name: client
generic_secret:
  secret:
    inline_string: "client_test_recheck"
)EOF";
  TestUtility::loadFromYaml(yaml_client_recheck, typed_secret);
  const auto decoded_resources_client_recheck = TestUtility::decodeResources({typed_secret});

  EXPECT_OK(client_callback->onConfigUpdate(decoded_resources_client_recheck.refvec_, ""));
  EXPECT_EQ(secret_reader.clientSecret(), "client_test_recheck");
  EXPECT_EQ(secret_reader.hmacSecret(), "token_test");
}

TEST_F(OAuth2Test, SecretsNotReadyReturnsServiceUnavailable) {
  auto secret_reader = std::make_shared<MockSecretReader>("asdf_client_secret_fdsa", "");
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(true);
  p.set_stat_prefix("my_prefix");
  auto* matcher = p.add_pass_through_matcher();
  matcher->set_name(":method");
  matcher->mutable_string_match()->set_exact("OPTIONS");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());
  init(makeFilterConfig(p, secret_reader).value());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::ServiceUnavailable, "Service Unavailable", _, _,
                             "OAuth2 secrets are not ready"));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(1, config_->stats().oauth_failure_.value());
}

// A request with no :path header (for example a plain CONNECT tunnel request, which the connection
// manager does not reject) must not cause a null dereference. The filter should fail closed with a
// BadRequest local reply and stop iteration rather than dereferencing the null :path.
TEST_F(OAuth2Test, MissingPathReturnsBadRequest) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Connect},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
  };

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "", _, _, "oauth_missing_path"));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, TlsClientAuthDoesNotRequireClientSecret) {
  auto secret_reader = std::make_shared<MockSecretReader>("", TEST_HMAC_SECRET);
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(true);
  p.set_stat_prefix("my_prefix");
  p.set_auth_type(::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                      OAuth2Config_AuthType_TLS_CLIENT_AUTH);
  auto* matcher = p.add_pass_through_matcher();
  matcher->set_name(":method");
  matcher->mutable_string_match()->set_exact("OPTIONS");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());
  init(makeFilterConfig(p, secret_reader).value());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

// Verifies that we fail constructing the filter if the authorization endpoint isn't a valid URL.
TEST_F(OAuth2Test, InvalidAuthorizationEndpoint) {
  // Create a filter config with an invalid authorization_endpoint URL.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  p.set_authorization_endpoint("INVALID_URL");
  // Add mandatory fields.
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%/redirected");
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact("redirected");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");

  // Attempt to create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  EXPECT_THAT(makeFilterConfig(p, secret_reader),
              StatusHelpers::HasStatusMessage(
                  "OAuth2 filter: invalid authorization endpoint URL 'INVALID_URL' in config."));
}

// A configured retry_on reaches the parsed policy instead of being overridden by the filter.
TEST_F(OAuth2Test, RetryPolicyRespectsConfiguredRetryOn) {
  auto config = getConfigWithRetryPolicy("connect-failure,refused-stream");

  ASSERT_NE(config->retryPolicy(), nullptr);
  EXPECT_EQ(config->retryPolicy()->retryOn(), Router::RetryPolicy::RETRY_ON_CONNECT_FAILURE |
                                                  Router::RetryPolicy::RETRY_ON_REFUSED_STREAM);
  EXPECT_EQ(config->retryPolicy()->numRetries(), 3);
}

// With the guard off, the legacy hardcoded conditions still override the configured retry_on.
TEST_F(OAuth2Test, RetryPolicyLegacyRetryOnOverride) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.oauth2_client_retries_respect_user_retry_on", "false"}});

  auto config = getConfigWithRetryPolicy("connect-failure,refused-stream");

  ASSERT_NE(config->retryPolicy(), nullptr);
  EXPECT_EQ(config->retryPolicy()->retryOn(), Router::RetryPolicy::RETRY_ON_5XX |
                                                  Router::RetryPolicy::RETRY_ON_GATEWAY_ERROR |
                                                  Router::RetryPolicy::RETRY_ON_CONNECT_FAILURE |
                                                  Router::RetryPolicy::RETRY_ON_RESET);
}

// A retry_policy that omits retry_on no longer inherits the legacy conditions, so nothing is
// retried: num_retries on its own does not enable retries.
TEST_F(OAuth2Test, RetryPolicyWithoutRetryOnRetriesNothing) {
  auto config = getConfigWithRetryPolicy("");

  ASSERT_NE(config->retryPolicy(), nullptr);
  EXPECT_EQ(config->retryPolicy()->retryOn(), 0);
}

// Verifies that the OAuth config is created with a default value for auth_scopes field when it is
// not set in proto/yaml.
TEST_F(OAuth2Test, DefaultAuthScope) {
  // Set up proto fields with no auth scope set.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(true);
  auto* matcher = p.add_pass_through_matcher();
  matcher->set_name(":method");
  matcher->mutable_string_match()->set_exact("OPTIONS");

  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

  // Create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();

  // resource is optional
  EXPECT_EQ(test_config_->encodedResourceQueryParams(), "");

  // Recreate the filter with current config and test if the scope was added
  // as a query parameter in response headers.
  init(test_config_);
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},

      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_DEFAULT_SCOPE + "&state=" + TEST_ENCODED_STATE},
  };

  // explicitly tell the validator to fail the validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, OnDestroyCancelsOAuthClient) {
  // The OAuth client is created lazily, so drive a request that actually reaches the token
  // endpoint before checking that onDestroy() cancels it.
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken(_, _, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  EXPECT_CALL(*oauth_client_, cancel());
  filter_->onDestroy();
}

// The OAuth client is only created when the filter actually needs to talk to the token endpoint;
// a request that is served straight from a valid cookie must not create one.
TEST_F(OAuth2Test, OAuthClientNotCreatedWhenNotNeeded) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthHMAC=some_oauth_hmac_value"},
  };

  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // No client was created, so there is nothing to cancel on teardown.
  EXPECT_CALL(*oauth_client_, cancel()).Times(0);
  filter_->onDestroy();
}

// Verifies that the CSRF token cookie expiration (Max-Age) uses the custom
// value from csrf_token_expires_in configuration.
TEST_F(OAuth2Test, CustomCsrfTokenExpiresIn) {
  // Create a filter config with a custom CSRF token expiration.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  // Set custom CSRF token expiration
  const int custom_csrf_token_expires_in = 1234;
  auto* csrf_token_expires_in = p.mutable_csrf_token_expires_in();
  csrf_token_expires_in->set_seconds(custom_csrf_token_expires_in);

  // Create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();

  init(test_config_);
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Explicitly tell the validator to fail the validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

  // Verify that the CSRF token cookie (OauthNonce) expiration is set to the custom value.
  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN +
           ";path=/;Max-Age=" + std::to_string(custom_csrf_token_expires_in) + ";secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN +
           ";path=/;Max-Age=" + std::to_string(custom_csrf_token_expires_in) + ";secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_DEFAULT_SCOPE + "&state=" + TEST_ENCODED_STATE},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

// Verifies that the code verifier token cookie expiration (Max-Age) uses the custom
// value from code_verifier_token_expires_in configuration.
TEST_F(OAuth2Test, CustomCodeVerifierTokenExpiresIn) {
  // Create a filter config with a custom code verifier token expiration.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  // Set custom code verifier token expiration
  const int custom_code_verifier_token_expires_in = 1234;
  auto* code_verifier_token_expires_in = p.mutable_code_verifier_token_expires_in();
  code_verifier_token_expires_in->set_seconds(custom_code_verifier_token_expires_in);

  // Create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();

  init(test_config_);
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Explicitly tell the validator to fail the validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

  // Verify that the CSRF token cookie (OauthNonce) expiration is set to the custom value.
  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=" +
           std::to_string(custom_code_verifier_token_expires_in) + ";secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=" +
           std::to_string(custom_code_verifier_token_expires_in) + ";secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_DEFAULT_SCOPE + "&state=" + TEST_ENCODED_STATE},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

// Verifies that query parameters in the authorization_endpoint URL are preserved.
TEST_F(OAuth2Test, PreservesQueryParametersInAuthorizationEndpoint) {
  // Create a filter config with an authorization_endpoint URL with query parameters.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/?foo=bar");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  // Create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();
  init(test_config_);
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Explicitly tell the validator to fail the validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

  // Verify that the foo=bar query parameter is preserved in the redirect.
  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&foo=bar"
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_DEFAULT_SCOPE + "&state=" + TEST_ENCODED_STATE},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, PreservesQueryParametersInAuthorizationEndpointWithUrlEncoding) {
  // Create a filter config with an authorization_endpoint URL with query parameters.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/?foo=bar");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  // Create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();
  init(test_config_);
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Explicitly tell the validator to fail the validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

  // Verify that the foo=bar query parameter is preserved in the redirect.
  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&foo=bar"
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_DEFAULT_SCOPE + "&state=" + TEST_ENCODED_STATE},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a sign out request.
 *
 * Expected behavior: the filter should redirect to the server name with cleared OAuth cookies.
 */
TEST_F(OAuth2Test, RequestSignout) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      // TODO(Huabing): remove these cookies once the old cookie names are removed.
      {Http::Headers::get().Cookie.get(), "OauthNonce=csrf_token"},
      {Http::Headers::get().Cookie.get(), "CodeVerifier=code_verifier"},
      {Http::Headers::get().Cookie.get(), "OauthNonce.1=csrf_token_1"},
      {Http::Headers::get().Cookie.get(), "CodeVerifier.1=code_verifier_1"},
      {Http::Headers::get().Cookie.get(), "OauthNonce.2=csrf_token_2"},
      {Http::Headers::get().Cookie.get(), "CodeVerifier.2=code_verifier_2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ(headers.Status()->value(), "302");
        EXPECT_EQ(headers.get(Http::Headers::get().SetCookie).size(), 11);
        EXPECT_EQ(headers.get(Http::Headers::get().Location)[0]->value().getStringView(),
                  "https://traffic.example.com/");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "OauthHMAC"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "BearerToken"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "IdToken"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "RefreshToken"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "OauthExpires"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "OauthNonce"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "CodeVerifier"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "OauthNonce.1"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "CodeVerifier.1"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "OauthNonce.2"), "deleted");
        EXPECT_EQ(Http::Utility::parseSetCookieValue(headers, "CodeVerifier.2"), "deleted");
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

struct LogoutTestParams {
  const char* name_;
  const char* cookie_;
  const char* query_;
};

class OAuth2LogoutTest : public OAuth2Test, public testing::WithParamInterface<LogoutTestParams> {
public:
  void addIdTokenCookie(Http::RequestHeaderMap& headers) {
    if (GetParam().cookie_ != nullptr) {
      headers.addCopy(Http::Headers::get().Cookie, GetParam().cookie_);
    }
  }
};

INSTANTIATE_TEST_SUITE_P(IdTokenCookies, OAuth2LogoutTest,
                         testing::Values(LogoutTestParams{"NonEmpty", "IdToken=xyztoken",
                                                          "id_token_hint=xyztoken&client_id=1"},
                                         LogoutTestParams{"Missing", nullptr, "client_id=1"},
                                         LogoutTestParams{"Empty", "IdToken=", "client_id=1"}),
                         [](const testing::TestParamInfo<LogoutTestParams>& info) {
                           return info.param.name_;
                         });

/**
 * Scenario: The OAuth filter receives a sign-out request when end session endpoint is configured.
 * The post_logout_redirect_uri is not defined and is not disabled.
 *
 * Expected behavior: the filter should redirect to the end session endpoint and use the
 * request-derived default
 * ``post_logout_redirect_uri`` query parameter (<scheme>://<host>/).
 */
TEST_P(OAuth2LogoutTest, RequestSignoutWhenEndSessionEndpointIsConfigured) {
  // Create a filter config with end session endpoint and openid scope.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");
  p.set_end_session_endpoint("https://auth.example.com/oauth/logout");
  p.add_auth_scopes("openid");

  // Create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();
  init(test_config_);

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };
  addIdTokenCookie(request_headers);

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       absl::StrCat("https://auth.example.com/oauth/logout?", GetParam().query_,
                    "&post_logout_redirect_uri=https%3A%2F%2Ftraffic.example.com%2F")},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a sign out request, ``end_session_endpoint`` is configured,
 * and ``post_logout_redirect_uri`` is overridden in the filter configuration.
 *
 * Expected behavior: the filter should redirect to the end session endpoint and use the configured
 * URI as the ``post_logout_redirect_uri`` query parameter, instead of the request-derived default.
 */
TEST_P(OAuth2LogoutTest, RequestSignoutWithCustomPostLogoutRedirectUri) {
  // Create a filter config with end session endpoint, post logout redirect uri and openid scope.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");
  p.set_end_session_endpoint("https://auth.example.com/oauth/logout");
  p.mutable_post_logout_redirect_uri()->set_uri("https://traffic.example.com/loggedout");
  p.add_auth_scopes("openid");

  // Create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();
  init(test_config_);

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };
  addIdTokenCookie(request_headers);

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       absl::StrCat("https://auth.example.com/oauth/logout?", GetParam().query_,
                    "&post_logout_redirect_uri=https%3A%2F%2Ftraffic.example.com%2Floggedout")},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a sign out request, ``end_session_endpoint`` is configured,
 * and ``post_logout_redirect_uri`` uses a header-formatter substitution token.
 *
 * Expected behavior: the filter should substitute the token against the inbound request before
 * percent-encoding the value and emitting it as the ``post_logout_redirect_uri`` query parameter.
 */
TEST_P(OAuth2LogoutTest, RequestSignoutWithFormattedPostLogoutRedirectUri) {
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");
  p.set_end_session_endpoint("https://auth.example.com/oauth/logout");
  p.mutable_post_logout_redirect_uri()->set_uri("%REQ(:scheme)%://app.example.com/loggedout");
  p.add_auth_scopes("openid");

  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();
  init(test_config_);

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };
  addIdTokenCookie(request_headers);

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       absl::StrCat("https://auth.example.com/oauth/logout?", GetParam().query_,
                    "&post_logout_redirect_uri=https%3A%2F%2Fapp.example.com%2Floggedout")},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a sign out request, ``end_session_endpoint`` is configured,
 * and ``post_logout_redirect_uri.disabled`` is true.
 *
 * Expected behavior: the filter should redirect to the end session endpoint without including the
 * ``post_logout_redirect_uri`` query parameter at all.
 */
TEST_P(OAuth2LogoutTest, RequestSignoutWithDisabledPostLogoutRedirectUri) {
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");
  p.set_end_session_endpoint("https://auth.example.com/oauth/logout");
  p.mutable_post_logout_redirect_uri()->set_disabled(true);
  p.add_auth_scopes("openid");

  // Create the OAuth config.
  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr test_config_;
  test_config_ = makeFilterConfig(p, secret_reader).value();
  init(test_config_);

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };
  addIdTokenCookie(request_headers);

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       absl::StrCat("https://auth.example.com/oauth/logout?", GetParam().query_)},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: ``post_logout_redirect_uri.uri`` contains an invalid header-formatter string.
 *
 * Expected behavior: because the URI formatter is only compiled when it will actually be used
 * (``end_session_endpoint`` is set and a ``uri`` is configured), an invalid format string does not
 * fail config load when ``end_session_endpoint`` is unset. Conversely, the same invalid format
 * string fails config load once ``end_session_endpoint`` is set, proving validation still happens
 * when the value is actually used.
 */
TEST_F(OAuth2Test, InvalidPostLogoutRedirectUriValidatedOnlyWhenUsed) {
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");
  // Invalid header-formatter command (PATH does not accept argument 'A').
  p.mutable_post_logout_redirect_uri()->set_uri("%PATH(A)%");
  p.add_auth_scopes("openid");

  auto secret_reader = std::make_shared<MockSecretReader>();

  // End_session_endpoint is not defined: the invalid formatter is never compiled,
  // so the config loads successfully.
  EXPECT_THAT(makeFilterConfig(p, secret_reader), StatusHelpers::IsOk());

  // End_session_endpoint is set: the invalid formatter is compiled and the config fails to load.
  p.set_end_session_endpoint("https://auth.example.com/oauth/logout");
  EXPECT_THAT(makeFilterConfig(p, secret_reader), ::testing::Not(StatusHelpers::IsOk()));
}

/**
 * Scenario: The OAuth filter receives a request to an arbitrary path with valid OAuth cookies
 * (cookie values and validation are mocked out)
 * In a real flow, the injected OAuth headers should be sanitized and replaced with legitimate
 * values.
 *
 * Expected behavior: the filter should let the request proceed, and sanitize the injected headers.
 */
TEST_F(OAuth2Test, OAuthOkPass) {
  Http::TestRequestHeaderMapImpl mock_request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer injected_malice!"},
  };

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer legit_token"},
  };

  // cookie-validation mocking
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  // Sanitized return reference mocking
  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_->decodeHeaders(mock_request_headers, false));

  // Ensure that existing OAuth forwarded headers got sanitized.
  EXPECT_EQ(mock_request_headers, expected_headers);

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

/**
 * Scenario: a request carrying a stream request id is processed by the filter.
 *
 * Expected behavior: the OAuth2 filter's application log lines include a RequestId tag whose value
 * matches the stream's request id (the same value as the access log %STREAM_ID% / x-request-id), so
 * application logs can be correlated with access logs on a per-request basis.
 */
TEST_F(OAuth2Test, LogsRequestIdTag) {
  const std::string request_id = "a765d063-2c3d-4b19-92d4-4486a16e7f50";
  StreamInfo::StreamIdProviderImpl id_provider{std::string(request_id)};
  EXPECT_CALL(decoder_callbacks_.stream_info_, getStreamIdProvider())
      .WillRepeatedly(Return(makeOptRef<const StreamInfo::StreamIdProvider>(id_provider)));

  Http::TestRequestHeaderMapImpl mock_request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Take the valid-HMAC-cookie path, which emits "skipping oauth flow due to valid hmac cookie".
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));
  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_LOG_CONTAINS("debug", absl::StrCat("\"RequestId\":\"", request_id, "\""),
                      { filter_->decodeHeaders(mock_request_headers, false); });
}

/**
 * Scenario: the filter processes a request whose stream has no request id provider.
 *
 * Expected behavior: the OAuth2 filter still logs, but the log line carries no RequestId tag.
 */
TEST_F(OAuth2Test, NoRequestIdTagWhenProviderAbsent) {
  // The default MockStreamInfo returns an empty StreamIdProvider, so no RequestId is emitted.
  Http::TestRequestHeaderMapImpl mock_request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));
  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_LOG_NOT_CONTAINS("debug", "RequestId",
                          { filter_->decodeHeaders(mock_request_headers, false); });
}

/**
 * Scenario: forward_id_token is configured with the Authorization header and the request carries
 * valid OAuth cookies.
 *
 * Expected behavior: the ID token is forwarded on the Authorization header using the Bearer prefix,
 * replacing any client-supplied Authorization value.
 */
TEST_F(OAuth2Test, ForwardIdTokenOnAuthorizationHeader) {
  init(getConfigWithIdTokenForwarding("Authorization"));

  Http::TestRequestHeaderMapImpl mock_request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer injected_malice!"},
  };

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer legit_id_token"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  std::string legit_id_token{"legit_id_token"};
  EXPECT_CALL(*validator_, idToken()).WillRepeatedly(ReturnRef(legit_id_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_->decodeHeaders(mock_request_headers, false));

  EXPECT_EQ(mock_request_headers, expected_headers);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

/**
 * Scenario: forward_id_token is configured with a custom header alongside forward_bearer_token, and
 * the request carries valid OAuth cookies.
 *
 * Expected behavior: the access token is forwarded on the Authorization header with the Bearer
 * prefix, and the raw ID token value is forwarded on the configured custom header.
 */
TEST_F(OAuth2Test, ForwardIdTokenOnCustomHeader) {
  init(getConfigWithIdTokenForwarding("x-id-token", true /* forward_bearer_token */));

  Http::TestRequestHeaderMapImpl mock_request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer legit_access_token"},
      {"x-id-token", "legit_id_token"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  std::string legit_access_token{"legit_access_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_access_token));
  std::string legit_id_token{"legit_id_token"};
  EXPECT_CALL(*validator_, idToken()).WillRepeatedly(ReturnRef(legit_id_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_->decodeHeaders(mock_request_headers, false));

  EXPECT_EQ(mock_request_headers, expected_headers);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

/**
 * Scenario: forward_id_token is configured on a custom header and OAuth fails, but the path matches
 * allow_failed_matcher so the request is forwarded upstream as unauthenticated. The client supplies
 * a spoofed value on the configured ID-token header.
 *
 * Expected behavior: the client-supplied ID-token header is stripped early, so the upstream never
 * receives a spoofed identity token on a request Envoy marked as OAuth failed.
 */
TEST_F(OAuth2Test, ForwardIdTokenCustomHeaderSanitizedOnAllowFailed) {
  init(getConfigWithIdTokenForwarding("x-id-token"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/allowfailed/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {"x-id-token", "spoofed-id-token"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // OAuth failed, but allow_failed_matcher lets the request continue unauthenticated.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // The spoofed ID-token header must have been removed before forwarding upstream.
  EXPECT_TRUE(request_headers.get(Http::LowerCaseString("x-id-token")).empty());
  EXPECT_EQ(request_headers.get(OAuth2Headers::get().OAuthStatus)[0]->value().getStringView(),
            "failed");
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_allow_failed_passthrough").value(), 1);
}

/**
 * Scenario: forward_id_token is configured on a custom header and the client supplies a spoofed
 * value on that header on a request with valid OAuth cookies.
 *
 * Expected behavior: the spoofed value is replaced with the ID token from the validated cookie.
 */
TEST_F(OAuth2Test, ForwardIdTokenCustomHeaderOverwritesSpoofedValue) {
  init(getConfigWithIdTokenForwarding("x-id-token"));

  Http::TestRequestHeaderMapImpl mock_request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {"x-id-token", "spoofed-id-token"},
  };

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {"x-id-token", "legit_id_token"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  std::string legit_id_token{"legit_id_token"};
  EXPECT_CALL(*validator_, idToken()).WillRepeatedly(ReturnRef(legit_id_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_->decodeHeaders(mock_request_headers, false));

  EXPECT_EQ(mock_request_headers, expected_headers);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

/**
 * Scenario: forward_id_token is configured on a custom header and a request matches
 * pass_through_matcher (so OAuth is bypassed). The client supplies a spoofed value on the
 * configured ID-token header.
 *
 * Expected behavior: the configured header is stripped before the pass-through bypass, so the
 * upstream never receives a client-supplied ID token even though OAuth processing is skipped.
 */
TEST_F(OAuth2Test, ForwardIdTokenCustomHeaderSanitizedOnPassThrough) {
  init(getConfigWithIdTokenForwarding("x-id-token"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Options},
      {Http::Headers::get().Scheme.get(), "https"},
      {"x-id-token", "spoofed-id-token"},
  };

  // Pass-through bypasses OAuth: the validator is never consulted.
  EXPECT_CALL(*validator_, setParams(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // The spoofed ID-token header must have been removed even though OAuth was bypassed.
  EXPECT_TRUE(request_headers.get(Http::LowerCaseString("x-id-token")).empty());
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_passthrough").value(), 1);
}

/**
 * Scenario: The OAuth filter receives a request to an arbitrary path with valid OAuth cookies
 * (cookie values and validation are mocked out), but with an invalid token in the Authorization
 * header and forwarding bearer token is disabled.
 *
 * Expected behavior: the filter should sanitize the Authorization header and let the request
 * proceed.
 */
TEST_F(OAuth2Test, OAuthOkPassButInvalidToken) {
  init(getConfig(false /* forward_bearer_token */));

  Http::TestRequestHeaderMapImpl mock_request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer injected_malice!"},
  };

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // cookie-validation mocking
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  // Sanitized return reference mocking
  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_->decodeHeaders(mock_request_headers, false));

  // Ensure that existing OAuth forwarded headers got sanitized.
  EXPECT_EQ(mock_request_headers, expected_headers);

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

/**
 * Scenario: The OAuth filter receives a request with a foreign token in the Authorization
 * header. This header should be forwarded when preserve authorization header is enabled
 * and forwarding bearer token is disabled.
 *
 * Expected behavior: the filter should forward the foreign token and let the request proceed.
 */
TEST_F(OAuth2Test, OAuthOkPreserveForeignAuthHeader) {
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */,
                 true /* preserve_authorization_header */));

  Http::TestRequestHeaderMapImpl mock_request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer ValidAuthorizationHeader"},
  };

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer ValidAuthorizationHeader"},
  };

  // cookie-validation mocking
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  // Sanitized return reference mocking
  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_->decodeHeaders(mock_request_headers, false));

  // Ensure that existing OAuth forwarded headers got sanitized.
  EXPECT_EQ(mock_request_headers, expected_headers);

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

TEST_F(OAuth2Test, SetBearerToken) {
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */));

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      // Cookies from other OAuth flows that should be ignored
      {Http::Headers::get().Cookie.get(), "OauthNonce.123456789abcdef0=csrf_token_from_other_flow"},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.123456789abcdef0=code_verifier_from_other_flow"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // Sanitized return reference mocking
  // std::string legit_token{"legit_token"};
  // EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  // Expected response after the callback & validation is complete - verifying we kept the
  // state and method of the original request, including the query string parameters.
  Http::TestRequestHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;"
                                             "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=604800;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com/original_path?var1=1&var2=2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

TEST_F(OAuth2Test, SetBearerTokenWithTlsClientAuth) {
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_TLS_CLIENT_AUTH
                 /* authType */));

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      // Cookies from other OAuth flows that should be ignored
      {Http::Headers::get().Cookie.get(), "OauthNonce.123456789abcdef0=csrf_token_from_other_flow"},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.123456789abcdef0=code_verifier_from_other_flow"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::TlsClientAuth));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, SetBearerTokenWithPrivateKeyJwt) {
  // Build proto config with PRIVATE_KEY_JWT auth type.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(false);
  p.mutable_use_refresh_token()->set_value(true);
  p.set_auth_type(::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                      OAuth2Config_AuthType_PRIVATE_KEY_JWT);
  p.mutable_private_key_jwt_config()->set_signing_algorithm(
      ::envoy::extensions::filters::http::oauth2::v3::PrivateKeyJwtConfig::RS256);
  p.mutable_private_key_jwt_config()->mutable_assertion_lifetime()->set_seconds(60);
  p.add_auth_scopes("user");
  auto* credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

  auto secret_reader = std::make_shared<PEMSecretReader>();
  FilterConfigSharedPtr config = makeFilterConfig(p, secret_reader).value();
  init(config);

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // The secret parameter will contain the JWT assertion (not the PEM key).
  // We use _ because the assertion contains time-dependent and random content.
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, _,
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::PrivateKeyJwt));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, PrivateKeyJwtInvalidKeyReturnsError) {
  // Use default MockSecretReader which returns a non-PEM string as the client secret.
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_PRIVATE_KEY_JWT));

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // The filter should fail to create the JWT assertion because the key is not valid PEM.
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, PrivateKeyJwtAudienceDefaultsToTokenEndpoint) {
  // When assertion_audience is not set, it should default to the token endpoint URL.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(false);
  p.set_auth_type(::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                      OAuth2Config_AuthType_PRIVATE_KEY_JWT);
  p.mutable_private_key_jwt_config()->set_signing_algorithm(
      ::envoy::extensions::filters::http::oauth2::v3::PrivateKeyJwtConfig::RS256);
  p.mutable_private_key_jwt_config()->mutable_assertion_lifetime()->set_seconds(60);
  // Do NOT set assertion_audience — it should default.
  auto* credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr config = makeFilterConfig(p, secret_reader).value();

  EXPECT_EQ(config->jwtAssertionAudience(), "auth.example.com/_oauth");
}

TEST_F(OAuth2Test, PrivateKeyJwtAudienceFromConfig) {
  // When assertion_audience is explicitly set, it should be used as-is.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(false);
  p.set_auth_type(::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                      OAuth2Config_AuthType_PRIVATE_KEY_JWT);
  p.mutable_private_key_jwt_config()->set_signing_algorithm(
      ::envoy::extensions::filters::http::oauth2::v3::PrivateKeyJwtConfig::RS256);
  p.mutable_private_key_jwt_config()->mutable_assertion_lifetime()->set_seconds(60);
  p.mutable_private_key_jwt_config()->set_assertion_audience("https://issuer.example.com");
  auto* credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  auto secret_reader = std::make_shared<MockSecretReader>();
  FilterConfigSharedPtr config = makeFilterConfig(p, secret_reader).value();

  EXPECT_EQ(config->jwtAssertionAudience(), "https://issuer.example.com");
}

TEST_F(OAuth2Test, PrivateKeyJwtUsesCustomAudienceInAssertion) {
  // Build proto config with a custom assertion_audience.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(false);
  p.mutable_use_refresh_token()->set_value(true);
  p.set_auth_type(::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                      OAuth2Config_AuthType_PRIVATE_KEY_JWT);
  p.mutable_private_key_jwt_config()->set_signing_algorithm(
      ::envoy::extensions::filters::http::oauth2::v3::PrivateKeyJwtConfig::RS256);
  p.mutable_private_key_jwt_config()->mutable_assertion_lifetime()->set_seconds(60);
  p.mutable_private_key_jwt_config()->set_assertion_audience("https://issuer.example.com");
  p.add_auth_scopes("user");
  auto* credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

  auto secret_reader = std::make_shared<PEMSecretReader>();
  FilterConfigSharedPtr config = makeFilterConfig(p, secret_reader).value();
  init(config);

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // Capture the client_assertion (3rd arg) so we can verify the aud claim.
  std::string captured_assertion;
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, _,
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::PrivateKeyJwt))
      .WillOnce(testing::SaveArg<2>(&captured_assertion));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  // Decode the JWT assertion and verify the aud claim is the custom audience.
  std::vector<absl::string_view> jwt_parts = absl::StrSplit(captured_assertion, '.');
  ASSERT_EQ(jwt_parts.size(), 3);
  std::string payload = Base64Url::decode(std::string(jwt_parts[1]));
  EXPECT_NE(std::string::npos, payload.find("\"aud\":\"https://issuer.example.com\""));
}

TEST_F(OAuth2Test, PrivateKeyJwtKeyIdFromSecretIncludedInAssertionHeader) {
  // Verify that when the secret carries a key ID, the JWT header includes the kid claim.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(false);
  p.mutable_use_refresh_token()->set_value(true);
  p.set_auth_type(::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                      OAuth2Config_AuthType_PRIVATE_KEY_JWT);
  p.mutable_private_key_jwt_config()->set_signing_algorithm(
      ::envoy::extensions::filters::http::oauth2::v3::PrivateKeyJwtConfig::RS256);
  p.mutable_private_key_jwt_config()->mutable_assertion_lifetime()->set_seconds(60);
  p.add_auth_scopes("user");
  auto* credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

  auto secret_reader = std::make_shared<PEMSecretReader>("test-kid-456");
  FilterConfigSharedPtr config = makeFilterConfig(p, secret_reader).value();
  init(config);

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  std::string captured_assertion;
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, _,
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::PrivateKeyJwt))
      .WillOnce(testing::SaveArg<2>(&captured_assertion));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  // Decode the JWT header and verify the kid claim is present.
  std::vector<absl::string_view> jwt_parts = absl::StrSplit(captured_assertion, '.');
  ASSERT_EQ(jwt_parts.size(), 3);
  std::string header = Base64Url::decode(std::string(jwt_parts[0]));
  EXPECT_NE(std::string::npos, header.find("\"kid\":\"test-kid-456\""));
}

TEST_F(OAuth2Test, PrivateKeyJwtNoKeyIdOmitsKidFromHeader) {
  // Verify that when the secret carries no key ID, the JWT header does not include a kid claim.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(false);
  p.mutable_use_refresh_token()->set_value(true);
  p.set_auth_type(::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                      OAuth2Config_AuthType_PRIVATE_KEY_JWT);
  p.mutable_private_key_jwt_config()->set_signing_algorithm(
      ::envoy::extensions::filters::http::oauth2::v3::PrivateKeyJwtConfig::RS256);
  p.mutable_private_key_jwt_config()->mutable_assertion_lifetime()->set_seconds(60);
  // Do NOT set key_id.
  p.add_auth_scopes("user");
  auto* credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

  auto secret_reader = std::make_shared<PEMSecretReader>();
  FilterConfigSharedPtr config = makeFilterConfig(p, secret_reader).value();
  init(config);

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  std::string captured_assertion;
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, _,
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::PrivateKeyJwt))
      .WillOnce(testing::SaveArg<2>(&captured_assertion));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  // Decode the JWT header and verify no kid claim is present.
  std::vector<absl::string_view> jwt_parts = absl::StrSplit(captured_assertion, '.');
  ASSERT_EQ(jwt_parts.size(), 3);
  std::string header = Base64Url::decode(std::string(jwt_parts[0]));
  EXPECT_EQ(std::string::npos, header.find("kid"));
}

TEST_F(OAuth2Test, SdsSecretReaderMultiEntrySecretProvidesKeyAndKeyId) {
  envoy::extensions::transport_sockets::tls::v3::GenericSecret client_secret;
  (*client_secret.mutable_secrets())[std::string(PrivateKeySecretEntry)].set_inline_string(
      "pem-data");
  (*client_secret.mutable_secrets())[std::string(KeyIdSecretEntry)].set_inline_string("my-key-id");

  envoy::extensions::transport_sockets::tls::v3::GenericSecret hmac_secret;
  hmac_secret.mutable_secret()->set_inline_string("hmac");

  SDSSecretReader reader(std::make_shared<Secret::GenericSecretConfigProviderImpl>(client_secret),
                         std::make_shared<Secret::GenericSecretConfigProviderImpl>(hmac_secret),
                         factory_context_.server_factory_context_.threadLocal(),
                         factory_context_.server_factory_context_.api(),
                         factory_context_.server_factory_context_.mainThreadDispatcher());

  // The PEM is reachable only as the signing key — never as an OAuth client secret, which the
  // non-JWT auth types would send to the token endpoint.
  EXPECT_EQ("", reader.clientSecret());
  EXPECT_EQ("pem-data", reader.privateKey());
  EXPECT_EQ("my-key-id", reader.keyId());
  EXPECT_EQ("hmac", reader.hmacSecret());
}

TEST_F(OAuth2Test, SdsSecretReaderSingleValueSecretHasNoKeyId) {
  envoy::extensions::transport_sockets::tls::v3::GenericSecret client_secret;
  client_secret.mutable_secret()->set_inline_string("pem-data");

  envoy::extensions::transport_sockets::tls::v3::GenericSecret hmac_secret;
  hmac_secret.mutable_secret()->set_inline_string("hmac");

  SDSSecretReader reader(std::make_shared<Secret::GenericSecretConfigProviderImpl>(client_secret),
                         std::make_shared<Secret::GenericSecretConfigProviderImpl>(hmac_secret),
                         factory_context_.server_factory_context_.threadLocal(),
                         factory_context_.server_factory_context_.api(),
                         factory_context_.server_factory_context_.mainThreadDispatcher());

  EXPECT_EQ("pem-data", reader.clientSecret());
  EXPECT_EQ("pem-data", reader.privateKey());
  EXPECT_EQ("", reader.keyId());
}

TEST_F(OAuth2Test, SdsSecretReaderMissingClientSecretProviderYieldsEmptyValues) {
  envoy::extensions::transport_sockets::tls::v3::GenericSecret hmac_secret;
  hmac_secret.mutable_secret()->set_inline_string("hmac");

  SDSSecretReader reader(nullptr,
                         std::make_shared<Secret::GenericSecretConfigProviderImpl>(hmac_secret),
                         factory_context_.server_factory_context_.threadLocal(),
                         factory_context_.server_factory_context_.api(),
                         factory_context_.server_factory_context_.mainThreadDispatcher());

  EXPECT_EQ("", reader.clientSecret());
  EXPECT_EQ("", reader.privateKey());
  EXPECT_EQ("", reader.keyId());
}

TEST_F(OAuth2Test, RefreshTokenWithPrivateKeyJwt) {
  // Build proto config with PRIVATE_KEY_JWT auth type and refresh tokens enabled.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(true);
  p.mutable_use_refresh_token()->set_value(true);
  p.set_auth_type(::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                      OAuth2Config_AuthType_PRIVATE_KEY_JWT);
  p.mutable_private_key_jwt_config()->set_signing_algorithm(
      ::envoy::extensions::filters::http::oauth2::v3::PrivateKeyJwtConfig::RS256);
  p.mutable_private_key_jwt_config()->mutable_assertion_lifetime()->set_seconds(60);
  p.add_auth_scopes("user");
  auto* credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());

  auto secret_reader = std::make_shared<PEMSecretReader>();
  FilterConfigSharedPtr config = makeFilterConfig(p, secret_reader).value();
  init(config);

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  // The assertion (third param) is built dynamically, so use _ matcher.
  EXPECT_CALL(*oauth_client_, asyncRefreshAccessToken(legit_refresh_token, TEST_CLIENT_ID, _,
                                                      AuthType::PrivateKeyJwt));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, RefreshTokenWithPrivateKeyJwtInvalidKey) {
  // Use default MockSecretReader (invalid PEM), refresh token flow.
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_PRIVATE_KEY_JWT));

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  // The assertion creation should fail because the key is not valid PEM.
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, SetBearerTokenWithDisableTokenEncryptionConfig) {
  TestScopedRuntime scoped_runtime;

  constexpr auto DisabledSameSite = ::envoy::extensions::filters::http::oauth2::v3::
      CookieConfig_SameSite::CookieConfig_SameSite_DISABLED;

  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false, DisabledSameSite, DisabledSameSite,
                 DisabledSameSite, DisabledSameSite, DisabledSameSite, DisabledSameSite,
                 DisabledSameSite, 0, 0, true /* disable_token_encryption */));

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  Http::TestRequestHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;"
                                             "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=access_code;path=/;Max-Age=600;secure;HttpOnly"},
      // The IdToken and RefreshToken cookies should be unencrypted since token encryption is
      // disabled.
      {Http::Headers::get().SetCookie.get(),
       "IdToken=some-id-token;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=some-refresh-token;path=/;Max-Age=604800;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com/original_path?var1=1&var2=2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

/**
 * Scenario: The OAuth filter receives a request without valid OAuth cookies to a non-callback URL
 * (indicating that the user needs to re-validate cookies or get 401'd).
 * This also tests both a forwarded http protocol from upstream and a plaintext connection.
 *
 * Expected behavior: the filter should redirect the user to the OAuth server with the credentials
 * in the query parameters.
 */
TEST_F(OAuth2Test, OAuthErrorNonOAuthHttpCallback) {
  // First construct the initial request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl first_request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // This is the immediate response - a redirect to the auth cluster.
  Http::TestResponseHeaderMapImpl first_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE + "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  // Fail the validation to trigger the OAuth flow.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // Check that the redirect includes the URL encoded query parameter characters
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&first_response_headers), true));

  // This represents the beginning of the OAuth filter.
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(first_request_headers, false));

  // This represents the callback request from the authorization server.
  Http::TestRequestHeaderMapImpl second_request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Deliberately fail the HMAC validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  // Invoke the callback logic. As a side effect, state_ will be populated.
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(second_request_headers, false));

  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(config_->clusterName(), "auth.example.com");

  // Expected response after the callback & validation is complete - verifying we kept the
  // state and method of the original request, including the query string parameters.
  Http::TestRequestHeaderMapImpl second_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "fV62OgLipChTQQC3UFgDp+l5sCiSb3zt7nCoJiVivWw=;"
                                             "path=/;Max-Age=;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(), "OauthExpires=;path=/;Max-Age=;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com/original_path?var1=1&var2=2"},
  };

  EXPECT_CALL(decoder_callbacks_,
              encodeHeaders_(HeaderMapEqualRef(&second_response_headers), true));

  filter_->finishGetAccessTokenFlow();

  // Deliberately fail the HMAC validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  // Invoke the callback logic. As a side effect, state_ will be populated.
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(second_request_headers, false));

  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(config_->clusterName(), "auth.example.com");
}

/**
 * Scenario: The OAuth filter receives a callback request with an error code
 */
TEST_F(OAuth2Test, OAuthErrorQueryString) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?error=someerrorcode&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "401"},
      {Http::Headers::get().ContentLength.get(), "18"}, // unauthorizedBodyMessage()
      {Http::Headers::get().ContentType.get(), "text/plain"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(decoder_callbacks_, encodeData(_, true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 1);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 0);
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server.
 *
 * Expected behavior: the filter should pause the request and call the OAuth client to get the
 * tokens.
 */
TEST_F(OAuth2Test, OAuthCallbackStartsAuthentication) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that lacks
 * a flow_id in the state parameter (The callback is from an older version of the Envoy).
 *
 * Expected behavior: the filter should use the legacy nonce and code verifier cookies to
 * continue the authentication flow.
 *
 * TODO(Huabing): Remove this test after once all supported releases understand suffixed names.
 */
TEST_F(OAuth2Test, OAuthCallbackStartsAuthenticationWithoutFlowIdInState) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(),
       "/_oauth?code=123&state=" + TEST_ENCODED_STATE_WITHOUT_FLOW_ID},
      {Http::Headers::get().Cookie.get(), "OauthNonce=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(), "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that has
 * an invalid CodeVerifier cookie.
 *
 * Expected behavior: the filter should fail the request and return a 401 Unauthorized response.
 */
TEST_F(OAuth2Test, OAuthCallbackWithInvalidOriginalURL) {
  // {"url":"htps:/traffic.example.com/original_path?var1=1&var2=2,"csrf_token":"${extracted}",
  // "flow_id":"${extracted}"}
  static const std::string state_without_csrf_token =
      "eyJ1cmwiOiJodHBzOi90cmFmZmljLmV4YW1wbGUuY29tL29yaWdpbmFsX3BhdGg_"
      "dmFyMT0xJnZhcjI9MiIsImNzcmZfdG9rZW4iOiIwMDAwMDAwMDA3NWJjZDE1Lm5hNmtydTR4MXBIZ29jU0llVS9tZHRI"
      "WW41OEdoMWJxd2VTNFhYb2lxVmc9IiwiZmxvd19pZCI6IjAwMDAwMDAwMDc1YmNkMTUifQ";
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + state_without_csrf_token},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that has
 * an invalid CodeVerifier cookie.
 *
 * Expected behavior: the filter should fail the request and return a 401 Unauthorized response.
 */
TEST_F(OAuth2Test, OAuthCallbackWithInvalidCodeVerifierCookie) {
  static const std::string invalid_encrypted_code_verifier = "Fc1bBwAAAAAVzVsHAAAAABjf";
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + invalid_encrypted_code_verifier},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that lacks
 * the CodeVerifier cookie.
 *
 * Expected behavior: the filter should fail the request and return a 401 Unauthorized response.
 */
TEST_F(OAuth2Test, OAuthCallbackWithoutCodeVerifierCookie) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that lacks a CSRF
 * token. This scenario simulates a CSRF attack where the original OAuth request was inserted to the
 * user's browser by a malicious actor, and the user was tricked into clicking on the link.
 *
 * Expected behavior: the filter should fail the request and return a 401 Unauthorized response.
 */
TEST_F(OAuth2Test, OAuthCallbackStartsAuthenticationNoCsrfToken) {
  // {"url":"https://traffic.example.com/original_path?var1=1&var2=2,"flow_id":"${extracted}"}
  static const std::string state_without_csrf_token =
      "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vb3JpZ2luYWxfcGF0aD92YXIxPTEmdmFyMj0yIiwiZmxv"
      "d19pZCI6IjAwMDAwMDAwMDc1YmNkMTUifQ";
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + state_without_csrf_token},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, OAuthCallbackStartsAuthenticationNoCsrfCookie) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, OAuthCallbackStartsAuthenticationUnmatchCsrfToken) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(),
       "OauthNonce.00000000075bcd15=not_match_state;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that with empty flow
 * id.
 *
 * Expected behavior: the filter should fail the request and return a 401 Unauthorized response.
 */
TEST_F(OAuth2Test, OAuthCallbackStartsAuthenticationEmptyFlowId) {
  // {"url":"https://traffic.example.com/original_path?var1=1&var2=2,"csrf_token":"${extracted}",
  // "flow_id":""}
  static const std::string state_without_flow_id =
      "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vb3JpZ2luYWxfcGF0aD92YXIxPTEmdmFyMj0yIiwiY3Ny"
      "Zl90b2tlbiI6IjAwMDAwMDAwMDc1YmNkMTUubmE2a3J1NHgxcEhnb2NTSWVVL21kdEhZbjU4R2gxYnF3ZVM0WFhvaXFW"
      "Zz0iLCJmbG93X2lkIjoiIn0";
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + state_without_flow_id},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that has an invalid
 * CSRF token (without Dot). This scenario simulates a CSRF attack where the original OAuth request
 * was inserted to the user's browser by a malicious actor, and the user was tricked into clicking
 * on the link.
 *
 * Expected behavior: the filter should fail the request and return a 401 Unauthorized response.
 */
TEST_F(OAuth2Test, OAuthCallbackStartsAuthenticationInvalidCsrfTokenWithoutDot) {
  // {"url":"https://traffic.example.com/original_path?var1=1&var2=2","csrf_token":"${extracted}","flow_id":"${extracted}"}
  static const std::string state_with_invalid_csrf_token =
      "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vb3JpZ2luYWxfcGF0aD92YXIxPTEmdmFyMj0yIiwiY3Ny"
      "Zl90b2tlbiI6IjAwMDAwMDAwMDc1YmNkMTUiLCJmbG93X2lkIjoiMDAwMDAwMDAwNzViY2QxNSJ9";

  static const std::string invalid_csrf_token_cookie = "00000000075bcd15";
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + state_with_invalid_csrf_token},
      {Http::Headers::get().Cookie.get(),
       "OauthNonce.00000000075bcd15=" + invalid_csrf_token_cookie},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that has an invalid
 * CSRF token (hmac doesn't match). This scenario simulates a CSRF attack where the original OAuth
 * request was inserted to the user's browser by a malicious actor, and the user was tricked into
 * clicking on the link.
 *
 * Expected behavior: the filter should fail the request and return a 401 Unauthorized response.
 */
TEST_F(OAuth2Test, OAuthCallbackStartsAuthenticationInvalidCsrfTokenInvalidHmac) {
  // {"url":"https://traffic.example.com/original_path?var1=1&var2=2","csrf_token":"${extracted}"}
  static const std::string state_with_invalid_csrf_token =
      "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vb3JpZ2luYWxfcGF0aD92YXIxPTEmdmFyMj0yIiwiY3Ny"
      "Zl90b2tlbiI6IjAwMDAwMDAwMDc1YmNkMTUuaW52YWxpZGhtYWMifQ";
  static const std::string invalid_csrf_token_cookie = "00000000075bcd15.invalidhmac";
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + state_with_invalid_csrf_token},
      {Http::Headers::get().Cookie.get(),
       "OauthNonce=" + invalid_csrf_token_cookie + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback request from the OAuth server that has a malformed
 * state. This scenario simulates a CSRF attack where the original OAuth request was inserted to the
 * user's browser by a malicious actor, and the user was tricked into clicking on the link.
 *
 * Expected behavior: the filter should fail the request and return a 401 Unauthorized response.
 */
TEST_F(OAuth2Test, OAuthCallbackStartsAuthenticationMalformedState) {
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));

  // {"url":"https://traffic.example.com/original_path?var1=1&var2=2","csrf_token":"}
  static const std::string state_with_invalid_csrf_token_json =
      "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vb3JpZ2luYWxfcGF0aD92YXIxPTEmdmFyMj0yIiwiY3Ny"
      "Zl90b2tlbiI6In0";

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(),
       "/_oauth?code=123&state=" + state_with_invalid_csrf_token_json},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  // Deliberately fail the HMAC Validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a request with an invalid CSRF token cookie.
 * This scenario simulates an attacker trying to forge a CSRF token.
 *
 * Expected behavior: the filter will ignore the invalid CSRF token and generate a new one
 */
TEST_F(OAuth2Test, RedirectToOAuthServerWithInvalidCSRFToken) {
  static const std::string invalid_csrf_token = "00000000075bcd15.invalidhmac";
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + invalid_csrf_token},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
  };

  // Explicitly fail the validation to trigger the OAuth flow.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE + "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: redirect_uri is built from X-Forwarded-* headers so that Envoy can sit behind a
 * gateway. An attacker injects X-Forwarded-Host: evil.com to try to make Envoy send the
 * OAuth flow to a host they control. allowed_redirect_domains restricts valid hosts to the
 * legitimate public host.
 *
 * Expected behavior: the formatted redirect_uri resolves to evil.com, fails the allow-list
 * check, and the filter rejects the request with 401 before contacting the IdP.
 */
TEST_F(OAuth2AllowedDomainsTest, RedirectUriHostNotInAllowList) {
  init(getAllowedDomainsConfig(
      /*allowed_domains=*/{"app.example.com"},
      /*redirect_uri=*/
      "%REQ(x-forwarded-proto?:scheme)%://%REQ(x-forwarded-host?:authority)%/_oauth"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path"},
      {Http::Headers::get().Host.get(), "internal.svc.cluster.local"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      // Attacker-injected header — formatter will substitute "evil.com" into redirect_uri.
      {"x-forwarded-host", "evil.com"},
      {"x-forwarded-proto", "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: original_request_uri is built from X-Forwarded-* headers so Envoy can sit behind a
 * gateway. An attacker injects X-Forwarded-Host: evil.com to try to bake a malicious host into
 * the OAuth `state` parameter (which is used as the post-auth redirect target). redirect_uri is
 * a static allowed value so it passes its own check — ensuring this test specifically exercises
 * the original_request_uri allow-list branch.
 *
 * Expected behavior: the formatted original_request_uri resolves to evil.com, fails the
 * allow-list check, and the filter rejects the request with 401 before contacting the IdP.
 */
TEST_F(OAuth2AllowedDomainsTest, OriginalRequestUriHostNotInAllowList) {
  init(getAllowedDomainsConfig(
      /*allowed_domains=*/{"app.example.com"},
      /*redirect_uri=*/"https://app.example.com/_oauth",
      /*original_request_uri=*/
      "%REQ(x-forwarded-proto?:scheme)%://%REQ(x-forwarded-host?:authority)%"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path"},
      {Http::Headers::get().Host.get(), "internal.svc.cluster.local"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      // Attacker-injected header — formatter will substitute "evil.com" into the state URL.
      {"x-forwarded-host", "evil.com"},
      {"x-forwarded-proto", "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: the formatted redirect_uri is not a parseable absolute URL (e.g. the formatter
 * template evaluated to garbage because an expected header was missing). When an allow-list is
 * configured, this must be rejected to avoid producing a malformed URL in the OAuth2 authorize
 * request. Parse-validity is only checked when allowed_redirect_domains is non-empty so that
 * deployments that have not opted into the allow-list feature see no behavior change.
 *
 * Expected behavior: the filter rejects the request with 401 before contacting the IdP.
 */
TEST_F(OAuth2AllowedDomainsTest, RedirectUriParseFailureIsRejected) {
  init(getAllowedDomainsConfig(
      // Allow-list must be populated for the parse check to run.
      /*allowed_domains=*/{"app.example.com"},
      // Literal, non-URL value: Http::Utility::Url::initialize() returns false on this input.
      /*redirect_uri=*/"not-a-url"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path"},
      {Http::Headers::get().Host.get(), "app.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: redirect_uri is valid but the formatted original_request_uri is not a parseable
 * absolute URL. Same rationale as RedirectUriParseFailureIsRejected — rejection is gated on
 * allowed_redirect_domains being configured.
 *
 * Expected behavior: the filter rejects the request with 401 before contacting the IdP.
 */
TEST_F(OAuth2AllowedDomainsTest, OriginalRequestUriParseFailureIsRejected) {
  init(getAllowedDomainsConfig(
      /*allowed_domains=*/{"app.example.com"},
      /*redirect_uri=*/"https://app.example.com/_oauth",
      // Literal, non-URL value: Http::Utility::Url::initialize() returns false on this input.
      /*original_request_uri=*/"not-a-url"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path"},
      {Http::Headers::get().Host.get(), "app.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: allowed_redirect_domains covers both the formatted redirect_uri and
 * original_request_uri.
 *
 * Expected behavior: the filter passes both allow-list checks and proceeds with the
 * usual 302 redirect to the identity provider.
 */
TEST_F(OAuth2AllowedDomainsTest, AllowedRedirectDomainsHappyPath) {
  init(getAllowedDomainsConfig(
      /*allowed_domains=*/{"traffic.example.com"},
      /*redirect_uri=*/"%REQ(:scheme)%://%REQ(:authority)%/_oauth",
      /*original_request_uri=*/"%REQ(:scheme)%://%REQ(:authority)%"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE + "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: allowed_redirect_domains is the empty list (feature unconfigured). redirect_uri
 * is set to a host that any non-empty allow-list would reject. This verifies that the empty
 * list is a genuine no-op and backward-compatible — the filter proceeds to the IdP redirect
 * without running the allow-list check.
 */
TEST_F(OAuth2AllowedDomainsTest, AllowedDomainsEmptyListIsNoOp) {
  init(getAllowedDomainsConfig(
      /*allowed_domains=*/{},
      /*redirect_uri=*/"https://arbitrary-host.example.net/_oauth"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256"
           "&redirect_uri=https%3A%2F%2Farbitrary-host.example.net%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE + "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: The OAuth filter receives a callback from the IdP. allowed_redirect_domains is set
 * to a wildcard pattern, and the host of the URL decoded from the `state` parameter matches
 * the wildcard.
 *
 * Expected behavior: the filter accepts the callback and proceeds with the token exchange
 * (asyncGetAccessToken is called).
 */
TEST_F(OAuth2AllowedDomainsTest, AllowedDomainsWildcardMatchOnCallback) {
  init(getAllowedDomainsConfig(/*allowed_domains=*/{"*.example.com"}));

  // TEST_ENCODED_STATE encodes the URL "https://traffic.example.com/original_path?var1=1&var2=2"
  // whose host "traffic.example.com" matches "*.example.com".
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: An attacker crafts an OAuth2 callback whose `state` parameter decodes to a URL on
 * a host that is not in allowed_redirect_domains. Without this check, the filter would redirect
 * the user to the attacker-controlled host after token exchange — a classic open redirect.
 *
 * Expected behavior: validateState() rejects the callback before the token exchange, so
 * asyncGetAccessToken is not called and a 401 is returned.
 */
TEST_F(OAuth2AllowedDomainsTest, AllowedDomainsRejectsCallbackStateHost) {
  // Allow-list that does NOT cover "traffic.example.com" (the host encoded in TEST_ENCODED_STATE).
  init(getAllowedDomainsConfig(/*allowed_domains=*/{"other.example.com"}));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // Token exchange must not be attempted when the state host is rejected.
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: Envoy sits behind a gateway that terminates the public hostname. :authority is the
 * internal host, X-Forwarded-Host / X-Forwarded-Proto carry the public one. Both redirect_uri
 * and original_request_uri are formatter templates that prefer the forwarded headers.
 *
 * Expected behavior: the formatted redirect_uri and the URL encoded into state both use the
 * public host (from X-Forwarded-*), not the internal :authority. allowed_redirect_domains
 * covers the public host so the checks pass, and a normal 302 to the IdP is issued.
 */
TEST_F(OAuth2AllowedDomainsTest, ForwardedHeadersDriveRedirectAndState) {
  init(getAllowedDomainsConfig(
      /*allowed_domains=*/{"app.example.com"},
      /*redirect_uri=*/
      "%REQ(x-forwarded-proto?:scheme)%://%REQ(x-forwarded-host?:authority)%/_oauth",
      /*original_request_uri=*/
      "%REQ(x-forwarded-proto?:scheme)%://%REQ(x-forwarded-host?:authority)%"));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      // :authority is the internal hostname Envoy sees.
      {Http::Headers::get().Host.get(), "internal.svc.cluster.local"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      // The gateway in front of Envoy forwards the public host/proto here.
      {"x-forwarded-host", "app.example.com"},
      {"x-forwarded-proto", "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // State URL decoded from this base64 is:
  //   https://app.example.com/original_path?var1=1&var2=2
  static const std::string TEST_ENCODED_STATE_PUBLIC_HOST =
      "eyJ1cmwiOiJodHRwczovL2FwcC5leGFtcGxlLmNvbS9vcmlnaW5hbF9wYXRoP3ZhcjE9MSZ2YXIyPTIiLCJjc3JmX3"
      "Rva2VuIjoiMDAwMDAwMDAwNzViY2QxNS5uYTZrcnU0eDFwSGdvY1NJZVUvbWR0SFluNThHaDFicXdlUzRYWG9pcVZn"
      "PSIsImZsb3dfaWQiOiIwMDAwMDAwMDA3NWJjZDE1In0";

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256"
           "&redirect_uri=https%3A%2F%2Fapp.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE_PUBLIC_HOST +
           "&resource=oauth2-resource"
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: Protoc in opted-in to allow OPTIONS requests to pass-through. This is important as
 * POST requests initiate an OPTIONS request first in order to ensure POST is supported. During a
 * preflight request where the client Javascript initiates a remote call to a different endpoint,
 * we don't want to fail the call immediately due to browser restrictions, and use existing
 * cookies instead (OPTIONS requests do not send OAuth cookies.)
 */
TEST_F(OAuth2Test, OAuthOptionsRequestAndContinue) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Options},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer xyz-header-token"}};

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Options},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer xyz-header-token"}};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(request_headers, expected_headers);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_passthrough").value(), 1);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 0);
}

/**
 * Scenario: The OAuth filter receives a request without valid OAuth cookies to a non-callback URL
 * that matches the deny_redirect_matcher.
 *
 * Expected behavior: the filter should should return 401 Unauthorized response.
 */
TEST_F(OAuth2Test, AjaxDoesNotRedirect) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
      {"X-Requested-With", "XMLHttpRequest"},
  };

  // explicitly tell the validator to fail the validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // Unauthorized response is expected instead of 302 redirect.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));

  EXPECT_EQ(1, config_->stats().oauth_failure_.value());
  EXPECT_EQ(0, config_->stats().oauth_unauthorized_rq_.value());
}

// Validates the behavior of the cookie validator.
TEST_F(OAuth2Test, CookieValidator) {
  expectValidCookies(CookieNames{"BearerToken", "OauthHMAC", "OauthExpires", "IdToken",
                                 "RefreshToken", "OauthNonce", "CodeVerifier"},
                     "");
}

// Validates the behavior of the cookie validator with custom cookie names.
TEST_F(OAuth2Test, CookieValidatorWithCustomNames) {
  expectValidCookies(CookieNames{"CustomBearerToken", "CustomOauthHMAC", "CustomOauthExpires",
                                 "CustomIdToken", "CustomRefreshToken", "CustomOauthNonce",
                                 "CustomCodeVerifier"},
                     "");
}

// Validates the behavior of the cookie validator with custom cookie domain.
TEST_F(OAuth2Test, CookieValidatorWithCookieDomain) {
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  auto cookie_names = CookieNames{"BearerToken",  "OauthHMAC",  "OauthExpires", "IdToken",
                                  "RefreshToken", "OauthNonce", "CodeVerifier"};
  const auto expires_at_s = DateUtil::nowToSeconds(test_time_.timeSystem()) + 5;

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(),
       fmt::format("{}={}", cookie_names.oauth_expires_, expires_at_s)},
      {Http::Headers::get().Cookie.get(),
       absl::StrCat(cookie_names.bearer_token_, "=", TEST_ENCRYPTED_ACCESS_TOKEN)},
      {Http::Headers::get().Cookie.get(),
       absl::StrCat(cookie_names.oauth_hmac_, "=PHLtlCLTIjfuAocmHmW8QzM3YSTRF6L+E3o6a1+TiS4=")},
  };

  auto cookie_validator =
      std::make_shared<OAuth2CookieValidator>(test_time_, cookie_names, "example.com");

  EXPECT_EQ(cookie_validator->token(), "");
  EXPECT_EQ(cookie_validator->refreshToken(), "");
  cookie_validator->setParams(request_headers, TEST_HMAC_SECRET);

  EXPECT_TRUE(cookie_validator->hmacIsValid());
  EXPECT_TRUE(cookie_validator->timestampIsValid());
  EXPECT_TRUE(cookie_validator->isValid());
}

// Validates the behavior of the cookie validator when the combination of some fields could be same.
TEST_F(OAuth2Test, CookieValidatorSame) {
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  auto cookie_names = CookieNames{"BearerToken",  "OauthHMAC",  "OauthExpires", "IdToken",
                                  "RefreshToken", "OauthNonce", "CodeVerifier"};
  const auto expires_at_s = DateUtil::nowToSeconds(test_time_.timeSystem()) + 5;

  // Host name is `traffic.example.com:101` and the expire time is 5.
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com:101"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(),
       fmt::format("{}={}", cookie_names.oauth_expires_, expires_at_s)},
      {Http::Headers::get().Cookie.get(),
       absl::StrCat(cookie_names.bearer_token_, "=", TEST_ENCRYPTED_ACCESS_TOKEN)},
      {Http::Headers::get().Cookie.get(),
       absl::StrCat(cookie_names.oauth_hmac_, "=eYef0itomg0CAjYygAfCLwmS2s1DaiL+N1Ql5V48o4o=")},
  };

  auto cookie_validator = std::make_shared<OAuth2CookieValidator>(test_time_, cookie_names, "");
  EXPECT_EQ(cookie_validator->token(), "");
  cookie_validator->setParams(request_headers, TEST_HMAC_SECRET);

  EXPECT_TRUE(cookie_validator->hmacIsValid());
  EXPECT_TRUE(cookie_validator->timestampIsValid());
  EXPECT_TRUE(cookie_validator->isValid());

  // If we advance time beyond 5s the timestamp should no longer be valid.
  test_time_.advanceTimeWait(std::chrono::seconds(6));

  EXPECT_FALSE(cookie_validator->timestampIsValid());
  EXPECT_FALSE(cookie_validator->isValid());

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  const auto new_expires_at_s = DateUtil::nowToSeconds(test_time_.timeSystem()) + 15;

  // Host name is `traffic.example.com:10` and the expire time is 15.
  // HMAC should be different from the above one with the separator fix.
  Http::TestRequestHeaderMapImpl request_headers_second{
      {Http::Headers::get().Host.get(), "traffic.example.com:10"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(),
       fmt::format("{}={}", cookie_names.oauth_expires_, new_expires_at_s)},
      {Http::Headers::get().Cookie.get(),
       absl::StrCat(cookie_names.bearer_token_, "=", TEST_ENCRYPTED_ACCESS_TOKEN)},
      {Http::Headers::get().Cookie.get(),
       absl::StrCat(cookie_names.oauth_hmac_, "=VSTrKslW8ZNUqwgP+6Ocm1+7+NcF8GG/e1dqKsq14rc=")},
  };

  cookie_validator->setParams(request_headers_second, TEST_HMAC_SECRET);

  EXPECT_TRUE(cookie_validator->hmacIsValid());
  EXPECT_TRUE(cookie_validator->timestampIsValid());
  EXPECT_TRUE(cookie_validator->isValid());

  // If we advance time beyond 15s the timestamp should no longer be valid.
  test_time_.advanceTimeWait(std::chrono::seconds(16));

  EXPECT_FALSE(cookie_validator->timestampIsValid());
  EXPECT_FALSE(cookie_validator->isValid());
}

// Validates the behavior of the cookie validator when the expires_at value is not a valid integer.
TEST_F(OAuth2Test, CookieValidatorInvalidExpiresAt) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthExpires=notanumber"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(), "OauthHMAC="
                                          "042KfjoL8OTsm8r4l6IO5dlxjzkaTDSyCaAibGI00bM="},
  };

  auto cookie_validator = std::make_shared<OAuth2CookieValidator>(
      test_time_,
      CookieNames{"BearerToken", "OauthHMAC", "OauthExpires", "IdToken", "RefreshToken",
                  "OauthNonce", "CodeVerifier"},
      "");
  cookie_validator->setParams(request_headers, TEST_HMAC_SECRET);

  EXPECT_TRUE(cookie_validator->hmacIsValid());
  EXPECT_FALSE(cookie_validator->timestampIsValid());
  EXPECT_FALSE(cookie_validator->isValid());
}

// Validates the behavior of the cookie validator when the expires_at value is not a valid integer.
TEST_F(OAuth2Test, CookieValidatorCanUpdateToken) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthExpires=notanumber"},
      {Http::Headers::get().Cookie.get(), "BearerToken=xyztoken;RefreshToken=dsdtoken;"},
  };

  auto cookie_validator = std::make_shared<OAuth2CookieValidator>(
      test_time_,
      CookieNames("BearerToken", "OauthHMAC", "OauthExpires", "IdToken", "RefreshToken",
                  "OauthNonce", "CodeVerifier"),
      "");
  cookie_validator->setParams(request_headers, "mock-secret");

  EXPECT_TRUE(cookie_validator->canUpdateTokenByRefreshToken());
}

// Verify that we 401 the request if the state query param doesn't contain a valid URL.
TEST_F(OAuth2Test, OAuthTestInvalidUrlInStateQueryParam) {
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));

  static const std::string state_with_invalid_url =
      "eyJ1cmwiOiJibGFoIiwiY3NyZl90b2tlbiI6IjAwMDAwMDAwMDc1YmNkMTUubmE2a3J1NHgxcEhnb2NTSWVVL21kdEhZ"
      "bjU4R2gxYnF3ZVM0WFhvaXFWZz0ifQ";
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Path.get(),
       "/_oauth?code=abcdefxyz123&scope=" + TEST_ENCODED_AUTH_SCOPES +
           "&state=" + state_with_invalid_url},
      {Http::Headers::get().Cookie.get(), "OauthExpires=123"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "OauthHMAC="
       "ZTRlMzU5N2Q4ZDIwZWE5ZTU5NTg3YTU3YTcxZTU0NDFkMzY1ZTc1NjMyODYyMj"
       "RlNjMxZTJmNTZkYzRmZTM0ZQ===="},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
  };

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "401"},
      {Http::Headers::get().ContentLength.get(), "18"},
      {Http::Headers::get().ContentType.get(), "text/plain"},
      // Invalid URL: we inject a few : in the middle of the URL.
  };

  // Succeed the HMAC validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  std::string legit_token{"access_code"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

// Verify that we 401 the request if the state query param contains the callback URL.
TEST_F(OAuth2Test, OAuthTestCallbackUrlInStateQueryParam) {
  // {"url":"https://traffic.example.com/_oauth","csrf_token":"${extracted}"}
  static const std::string state_with_callback_url =
      "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vX29hdXRoIiwiY3NyZl90b2tlbiI6IjAwMDAwMDAwMDc1"
      "YmNkMTUubmE2a3J1NHgxcEhnb2NTSWVVL21kdEhZbjU4R2gxYnF3ZVM0WFhvaXFWZz0ifSA";

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Path.get(),
       "/_oauth?code=abcdefxyz123&scope=" + TEST_ENCODED_AUTH_SCOPES +
           "&state=" + state_with_callback_url},

      {Http::Headers::get().Cookie.get(), "OauthExpires=123"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "OauthHMAC="
       "ZTRlMzU5N2Q4ZDIwZWE5ZTU5NTg3YTU3YTcxZTU0NDFkMzY1ZTc1NjMyODYyMj"
       "RlNjMxZTJmNTZkYzRmZTM0ZQ===="},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
  };

  Http::TestRequestHeaderMapImpl expected_response_headers{
      {Http::Headers::get().Status.get(), "401"},
      {Http::Headers::get().ContentLength.get(), "18"},
      {Http::Headers::get().ContentType.get(), "text/plain"},
  };

  // Succeed the HMAC validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  std::string legit_token{"access_code"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_CALL(decoder_callbacks_,
              encodeHeaders_(HeaderMapEqualRef(&expected_response_headers), false));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, OAuthTestUpdatePathAfterSuccess) {
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Path.get(),
       "/_oauth?code=abcdefxyz123&scope=" + TEST_ENCODED_AUTH_SCOPES +
           "&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthExpires=123"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "OauthHMAC="
       "ZTRlMzU5N2Q4ZDIwZWE5ZTU5NTg3YTU3YTcxZTU0NDFkMzY1ZTc1NjMyODYyMj"
       "RlNjMxZTJmNTZkYzRmZTM0ZQ===="},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
  };

  Http::TestRequestHeaderMapImpl expected_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com/original_path?var1=1&var2=2"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
  };

  // Succeed the HMAC validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  std::string legit_token{"access_code"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_CALL(decoder_callbacks_,
              encodeHeaders_(HeaderMapEqualRef(&expected_response_headers), true));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));

  EXPECT_EQ(request_headers.getHostValue(), "traffic.example.com");
  EXPECT_EQ(request_headers.getMethodValue(), Http::Headers::get().MethodValues.Get);
  EXPECT_EQ(request_headers.getPathValue(),
            "/_oauth?code=abcdefxyz123&scope=" + TEST_ENCODED_AUTH_SCOPES +
                "&state=" + TEST_ENCODED_STATE);
  auto auth_header = request_headers.get(Http::CustomHeaders::get().Authorization);
  EXPECT_EQ(auth_header[0]->value().getStringView(), "Bearer access_code");

  auto cookies = Http::Utility::parseCookies(request_headers);
  EXPECT_EQ(cookies["OauthExpires"], "123");
  EXPECT_EQ(cookies["BearerToken"], "access_code");
  EXPECT_EQ(
      cookies["OauthHMAC"],
      "ZTRlMzU5N2Q4ZDIwZWE5ZTU5NTg3YTU3YTcxZTU0NDFkMzY1ZTc1NjMyODYyMjRlNjMxZTJmNTZkYzRmZTM0ZQ====");
  EXPECT_EQ(cookies["OauthNonce.00000000075bcd15"], TEST_CSRF_TOKEN);
}

/**
 * Testing oauth state with cookie domain.
 *
 * Expected behavior: Cookie domain should be set to the domain in the config.
 */
TEST_F(OAuth2Test, OAuthTestFullFlowPostWithCookieDomain) {
  init(getConfig(true, true,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, true /* set_cookie_domain */));
  // First construct the initial request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl first_request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // This is the immediate response - a redirect to the auth cluster.
  Http::TestResponseHeaderMapImpl first_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN +
           ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE + "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  // Fail the validation to trigger the OAuth flow.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

  // Check that the redirect includes URL encoded query parameter characters.
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&first_response_headers), true));

  // This represents the beginning of the OAuth filter.
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(first_request_headers, false));

  // This represents the callback request from the authorization server.
  Http::TestRequestHeaderMapImpl second_request_headers{
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };
  // Deliberately fail the HMAC validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  // Invoke the callback logic. As a side effect, state_ will be populated.
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(second_request_headers, false));

  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(config_->clusterName(), "auth.example.com");

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  const std::chrono::seconds expiredTime(10);
  filter_->updateTokens("access_code", "some-id-token", "some-refresh-token", expiredTime);

  // Expected response after the callback & validation is complete - verifying we kept the
  // state and method of the original request, including the query string parameters.
  Http::TestRequestHeaderMapImpl second_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=seD1HFQMr2pDwXgZKYQ1+D8R/p8tCa2fO8xTmfAgAUg=;"
       "domain=example.com;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=10;domain=example.com;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";domain=example.com;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN +
           ";domain=example.com;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";domain=example.com;path=/;Max-Age=604800;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 "
       "GMT;domain=example.com"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 "
       "GMT;domain=example.com"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 "
       "GMT;domain=example.com"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 "
       "GMT;domain=example.com"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com/original_path?var1=1&var2=2"},
  };

  EXPECT_CALL(decoder_callbacks_,
              encodeHeaders_(HeaderMapEqualRef(&second_response_headers), true));

  filter_->finishGetAccessTokenFlow();
}

/**
 * Testing oauth state with special characters that must be escaped in JSON.
 *
 * Expected behavior: the JSON string in the state query parameter should be correctly escaped and
 * the final redirect should equal the original request.
 */
TEST_F(OAuth2Test, OAuthTestFullFlowPostWithSpecialCharactersForJson) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */));
  const std::string url_with_special_characters =
      R"(/original_path?query="value"&key=val\ue#frag<ment>{data}[info]|test\^space)";
  const std::string test_encoded_state_with_special_characters =
      "eyJ1cmwiOiJodHRwczovL3RyYWZmaWMuZXhhbXBsZS5jb20vb3JpZ2luYWxfcGF0aD9xdWVyeT1cInZhbHVlXCIma2V5"
      "PXZhbFxcdWUjZnJhZzxtZW50PntkYXRhfVtpbmZvXXx0ZXN0XFxec3BhY2UiLCJjc3JmX3Rva2VuIjoiMDAwMDAwMDAw"
      "NzViY2QxNS5uYTZrcnU0eDFwSGdvY1NJZVUvbWR0SFluNThHaDFicXdlUzRYWG9pcVZnPSIsImZsb3dfaWQiOiIwMDAw"
      "MDAwMDA3NWJjZDE1In0";

  // First construct the initial request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl first_request_headers{
      {Http::Headers::get().Path.get(), url_with_special_characters},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // This is the immediate response - a redirect to the auth cluster.
  Http::TestResponseHeaderMapImpl first_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + test_encoded_state_with_special_characters +
           "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%"
           "3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  // Fail the validation to trigger the OAuth flow.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

  // Check that the redirect includes URL encoded query parameter characters.
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&first_response_headers), true));

  // This represents the beginning of the OAuth filter.
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(first_request_headers, false));

  // This represents the callback request from the authorization server.
  Http::TestRequestHeaderMapImpl second_request_headers{
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Path.get(),
       "/_oauth?code=123&state=" + test_encoded_state_with_special_characters},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };
  // Deliberately fail the HMAC validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  // Invoke the callback logic. As a side effect, state_ will be populated.
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(second_request_headers, false));

  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(config_->clusterName(), "auth.example.com");

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  const std::chrono::seconds expiredTime(10);
  filter_->updateTokens("access_code", "some-id-token", "some-refresh-token", expiredTime);

  // Expected response after the callback & validation is complete - verifying we kept the
  // state and method of the original request, including the query string parameters.
  Http::TestRequestHeaderMapImpl second_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "UzbL/bzvWEP8oaoPDfQrD0zu6zC6m0yBOowKx1Mdr6o=;"
                                             "path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(), "OauthExpires=10;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=604800;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com" + url_with_special_characters},
  };

  EXPECT_CALL(decoder_callbacks_,
              encodeHeaders_(HeaderMapEqualRef(&second_response_headers), true));

  filter_->finishGetAccessTokenFlow();
}

// When disable_id_token_set_cookie is `true`, then during the access token flow the filter should
// *not* set the IdToken cookie in the 302 response and should produce an HMAC that does not
// consider the id-token.
TEST_F(OAuth2Test, SetCookieIgnoresIdTokenWhenDisabledAccessToken) {
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 0 /* default_refresh_token_expires_in */,
                 false /* preserve_authorization_header */,
                 true /* disable_id_token_set_cookie */));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  // Expected response after the callback & validation is complete - verifying id-token is not set.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "kEbe8eYQkIkoHDQSzf1e38bSXNrgFCSEUWHZtEX6Q4c=;"
                                             "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=604800;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com/original_path?var1=1&var2=2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  // An ID token is still received from the IdP, but not set in the response headers above.
  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

// When disable_id_token_set_cookie is `true`, then during the access token flow the filter should
// *not* set the IdToken cookie in the 302 response and should produce an HMAC that does not
// consider the id-token.
TEST_F(OAuth2Test, SetCookieIgnoresTokensWhenAllTokensAreDisabled1) {
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 0 /* default_refresh_token_expires_in */,
                 false /* preserve_authorization_header */, true /* disable_id_token_set_cookie */,
                 false /* set_cookie_domain */, true /* disable_access_token_set_cookie */,
                 true /* disable_refresh_token_set_cookie */));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  // Expected response after the callback & validation is complete - verifying tokens are not set.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "Crs4S83olTGsGL7jbxBWw37gvuv0P2WbOvGTr/F6Z0o=;"
                                             "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com/original_path?var1=1&var2=2"},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  // All Tokens are still received from the IdP, but not set in the response headers above.
  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

/**
 * Testing oauth response after tokens are set.
 *
 * Expected behavior: cookies are set.
 */

std::string oauthHMAC;

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokens) {
  oauthHMAC = "fueOhiagmqQRQSxerTj/KZ065YXYk5SOiLtEvm9qlyA=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokensUseRefreshToken) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */));
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=604800;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokensUseRefreshTokenAndDefaultRefreshTokenExpiresIn) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */));
  TestScopedRuntime scoped_runtime;
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=1200;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

/**
 * Scenario: The Oauth filter saves cookies with tokens after successful receipt of the tokens.
 *
 * Expected behavior: The lifetime of the refresh token cookie is taken from the exp claim of the
 * refresh token.
 */

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokensUseRefreshTokenAndRefreshTokenExpiresInFromJwt) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */));
  oauthHMAC = "CmrSZUsPEF1D4UgEnuz2d2s878YnAoOpxQCtE9LJ89M=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  const std::string refreshToken =
      "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
      "eyJ1bmlxdWVfbmFtZSI6ImFsZXhjZWk4OCIsInN1YiI6ImFsZXhjZWk4OCIsImp0aSI6IjQ5ZTFjMzc1IiwiYXVkIjoi"
      "dGVzdCIsIm5iZiI6MTcwNzQxNDYzNSwiZXhwIjoyNTU0NDE2MDAwLCJpYXQiOjE3MDc0MTQ2MzYsImlzcyI6ImRvdG5l"
      "dC11c2VyLWp3dHMifQ.LaGOw6x0-m7r-WzxgCIdPnAfp0O1hy6mW4klq9Vs2XM";
  const std::string encrypted_refresh_token =
      "Fc1bBwAAAAAVzVsHAAAAANmnPnluIb9exn3WlbkgaDHNTVoZUE-1O8H_"
      "amXtsHZWG04QXuzJxsFxxe58HpCeWYx7QYi886mP3fCWDBrOJZ4DkwJjQXtvp9VdmKhCr1qCYQ9mSdv6GY50g-aOOr-"
      "x1wXNGCfnURYA48u2BulYuHqG2FzNAfbPo8uNO0IS3CUNE3C9gLcs4gHq9AjMwXVe3PLxV0ihrcXCUVp0ao9R2k2Ki1V"
      "LZpaH6ntay0IUJft2hjvq3lVvtCakEH0LYmzx9G0MGwaqiaeeFBNQyCY9iji5BOAfFezKnLKAvsYn2egVDHEFXCCSUW2"
      "3YEA57eGNDrs1PIZXRvLrjyJCiBE-0Iiq74MgHSG6usBK21wks8VOGyIy3qRkz-LcmgLX9ZB1lA";

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + encrypted_refresh_token + ";path=/;Max-Age=2554415000;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", refreshToken,
                                   std::chrono::seconds(600));
}

/**
 * Scenario: The Oauth filter doesn't save cookie with refresh token because the token is expired.
 *
 * Expected behavior: The age of the cookie with refresh token is equal to zero.
 */

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokensUseRefreshTokenAndExpiredRefreshToken) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */));
  TestScopedRuntime scoped_runtime;
  oauthHMAC = "73RuBwU3Kx/7RP4N1yy+8QnhARjA15QOoxdKD7zk1pI=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(2554515000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  const std::string refreshToken =
      "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
      "eyJ1bmlxdWVfbmFtZSI6ImFsZXhjZWk4OCIsInN1YiI6ImFsZXhjZWk4OCIsImp0aSI6IjQ5ZTFjMzc1IiwiYXVkIjoi"
      "dGVzdCIsIm5iZiI6MTcwNzQxNDYzNSwiZXhwIjoyNTU0NDE2MDAwLCJpYXQiOjE3MDc0MTQ2MzYsImlzcyI6ImRvdG5l"
      "dC11c2VyLWp3dHMifQ.LaGOw6x0-m7r-WzxgCIdPnAfp0O1hy6mW4klq9Vs2XM";
  const std::string encrypted_refresh_token =
      "Fc1bBwAAAAAVzVsHAAAAANmnPnluIb9exn3WlbkgaDHNTVoZUE-1O8H_"
      "amXtsHZWG04QXuzJxsFxxe58HpCeWYx7QYi886mP3fCWDBrOJZ4DkwJjQXtvp9VdmKhCr1qCYQ9mSdv6GY50g-aOOr-"
      "x1wXNGCfnURYA48u2BulYuHqG2FzNAfbPo8uNO0IS3CUNE3C9gLcs4gHq9AjMwXVe3PLxV0ihrcXCUVp0ao9R2k2Ki1V"
      "LZpaH6ntay0IUJft2hjvq3lVvtCakEH0LYmzx9G0MGwaqiaeeFBNQyCY9iji5BOAfFezKnLKAvsYn2egVDHEFXCCSUW2"
      "3YEA57eGNDrs1PIZXRvLrjyJCiBE-0Iiq74MgHSG6usBK21wks8VOGyIy3qRkz-LcmgLX9ZB1lA";

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=2554515600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + encrypted_refresh_token + ";path=/;Max-Age=0;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", refreshToken,
                                   std::chrono::seconds(600));
}

/**
 * Scenario: The Oauth filter receives the refresh token without exp claim.
 *
 * Expected behavior: The age of the cookie with refresh token is equal to default value.
 */

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokensUseRefreshTokenAndNoExpClaimInRefreshToken) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */));
  TestScopedRuntime scoped_runtime;
  oauthHMAC = "euROdA+Ca4p/9JoMnX50fiqHormIWP/S+Fse+wD+V8I=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  const std::string refreshToken =
      "eyJhbGciOiJIUzI1NiJ9."
      "eyJSb2xlIjoiQWRtaW4iLCJJc3N1ZXIiOiJJc3N1ZXIiLCJVc2VybmFtZSI6IkphdmFJblVzZSIsImlhdCI6MTcwODA2"
      "NDcyOH0.92H-X2Oa4ECNmFLZBWBHP0BJyEHDprLkEIc2JBJYwkI";
  const std::string encrypted_refresh_token =
      "Fc1bBwAAAAAVzVsHAAAAANmnPnluIb9exn3WlbkgaDE7Qej3gaQyBPqvzoNiSVn8-sv2lmZF7nT3OVnBe7X-KK-"
      "jOOVaiHesGNEsPt5F0CmkMytmf-t0VMASmnC8FhgnCsRkf2XHL_"
      "z18YGJTvbHgc6QDdKUDwGuMTL048BdQYelXZ9nwtNchSkbZIa8yUf5wrZtEvFpOzE-brHaI3LOWmHaQ27h_"
      "lm5eH0qKwMy_jXZMXhxzO_-Rrz9XBlVwIMP";

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + encrypted_refresh_token + ";path=/;Max-Age=1200;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", refreshToken,
                                   std::chrono::seconds(600));
}

/**
 * Scenario: The Oauth filter saves cookies with tokens after successful receipt of the tokens.
 *
 * Expected behavior: The lifetime of the id token cookie is taken from the exp claim of the
 * id token.
 */

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokensIdTokenExpiresInFromJwt) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */));
  TestScopedRuntime scoped_runtime;
  oauthHMAC = "MqrMKGLbdIEogLWZPRffaVTXDGRRveG3gn9bZu5Gd4Q=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  const std::string id_token =
      "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
      "eyJ1bmlxdWVfbmFtZSI6ImFsZXhjZWk4OCIsInN1YiI6ImFsZXhjZWk4OCIsImp0aSI6IjQ5ZTFjMzc1IiwiYXVkIjoi"
      "dGVzdCIsIm5iZiI6MTcwNzQxNDYzNSwiZXhwIjoyNTU0NDE2MDAwLCJpYXQiOjE3MDc0MTQ2MzYsImlzcyI6ImRvdG5l"
      "dC11c2VyLWp3dHMifQ.LaGOw6x0-m7r-WzxgCIdPnAfp0O1hy6mW4klq9Vs2XM";
  const std::string encrypted_id_token =
      "Fc1bBwAAAAAVzVsHAAAAANmnPnluIb9exn3WlbkgaDHNTVoZUE-1O8H_"
      "amXtsHZWG04QXuzJxsFxxe58HpCeWYx7QYi886mP3fCWDBrOJZ4DkwJjQXtvp9VdmKhCr1qCYQ9mSdv6GY50g-aOOr-"
      "x1wXNGCfnURYA48u2BulYuHqG2FzNAfbPo8uNO0IS3CUNE3C9gLcs4gHq9AjMwXVe3PLxV0ihrcXCUVp0ao9R2k2Ki1V"
      "LZpaH6ntay0IUJft2hjvq3lVvtCakEH0LYmzx9G0MGwaqiaeeFBNQyCY9iji5BOAfFezKnLKAvsYn2egVDHEFXCCSUW2"
      "3YEA57eGNDrs1PIZXRvLrjyJCiBE-0Iiq74MgHSG6usBK21wks8VOGyIy3qRkz-LcmgLX9ZB1lA";

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + encrypted_id_token + ";path=/;Max-Age=2554415000;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=1200;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", id_token, "some-refresh-token",
                                   std::chrono::seconds(600));
}

/**
 * Scenario: The OAuth filter saves cookies with tokens after successful receipt of the tokens,
 * with use_access_token_expiry_for_id_token_cookie enabled.
 *
 * Expected behavior: The lifetime of the ID token cookie is taken from the ``expires_in`` field
 * of the access token response even though the ID token JWT contains a valid exp claim.
 */
TEST_F(OAuth2Test, OAuthAccessTokenSuccessWithTokensIdTokenUsesAccessTokenExpiry) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */, false, false, false, false, false,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 0, 0, false, "", "", "", "", "", "", "", false, false, false, false, false, false,
                 false, true /* use_access_token_expiry_for_id_token_cookie */));
  TestScopedRuntime scoped_runtime;
  oauthHMAC = "MqrMKGLbdIEogLWZPRffaVTXDGRRveG3gn9bZu5Gd4Q=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  const std::string id_token =
      "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
      "eyJ1bmlxdWVfbmFtZSI6ImFsZXhjZWk4OCIsInN1YiI6ImFsZXhjZWk4OCIsImp0aSI6IjQ5ZTFjMzc1IiwiYXVkIjoi"
      "dGVzdCIsIm5iZiI6MTcwNzQxNDYzNSwiZXhwIjoyNTU0NDE2MDAwLCJpYXQiOjE3MDc0MTQ2MzYsImlzcyI6ImRvdG5l"
      "dC11c2VyLWp3dHMifQ.LaGOw6x0-m7r-WzxgCIdPnAfp0O1hy6mW4klq9Vs2XM";
  const std::string encrypted_id_token =
      "Fc1bBwAAAAAVzVsHAAAAANmnPnluIb9exn3WlbkgaDHNTVoZUE-1O8H_"
      "amXtsHZWG04QXuzJxsFxxe58HpCeWYx7QYi886mP3fCWDBrOJZ4DkwJjQXtvp9VdmKhCr1qCYQ9mSdv6GY50g-aOOr-"
      "x1wXNGCfnURYA48u2BulYuHqG2FzNAfbPo8uNO0IS3CUNE3C9gLcs4gHq9AjMwXVe3PLxV0ihrcXCUVp0ao9R2k2Ki1V"
      "LZpaH6ntay0IUJft2hjvq3lVvtCakEH0LYmzx9G0MGwaqiaeeFBNQyCY9iji5BOAfFezKnLKAvsYn2egVDHEFXCCSUW2"
      "3YEA57eGNDrs1PIZXRvLrjyJCiBE-0Iiq74MgHSG6usBK21wks8VOGyIy3qRkz-LcmgLX9ZB1lA";

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + encrypted_id_token + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=1200;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", id_token, "some-refresh-token",
                                   std::chrono::seconds(600));
}

/**
 * Scenario: The Oauth filter doesn't save cookie with id token because the token is expired.
 *
 * Expected behavior: The age of the cookie with the id token is equal to zero.
 */

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokensExpiredIdToken) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */));
  TestScopedRuntime scoped_runtime;
  oauthHMAC = "eQmiVNw3uAZixmzqtd75kD/0MeSJzS/ROl99NNfWoyU=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(2554515000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  const std::string id_token =
      "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
      "eyJ1bmlxdWVfbmFtZSI6ImFsZXhjZWk4OCIsInN1YiI6ImFsZXhjZWk4OCIsImp0aSI6IjQ5ZTFjMzc1IiwiYXVkIjoi"
      "dGVzdCIsIm5iZiI6MTcwNzQxNDYzNSwiZXhwIjoyNTU0NDE2MDAwLCJpYXQiOjE3MDc0MTQ2MzYsImlzcyI6ImRvdG5l"
      "dC11c2VyLWp3dHMifQ.LaGOw6x0-m7r-WzxgCIdPnAfp0O1hy6mW4klq9Vs2XM";
  const std::string encrypted_id_token =
      "Fc1bBwAAAAAVzVsHAAAAANmnPnluIb9exn3WlbkgaDHNTVoZUE-1O8H_"
      "amXtsHZWG04QXuzJxsFxxe58HpCeWYx7QYi886mP3fCWDBrOJZ4DkwJjQXtvp9VdmKhCr1qCYQ9mSdv6GY50g-aOOr-"
      "x1wXNGCfnURYA48u2BulYuHqG2FzNAfbPo8uNO0IS3CUNE3C9gLcs4gHq9AjMwXVe3PLxV0ihrcXCUVp0ao9R2k2Ki1V"
      "LZpaH6ntay0IUJft2hjvq3lVvtCakEH0LYmzx9G0MGwaqiaeeFBNQyCY9iji5BOAfFezKnLKAvsYn2egVDHEFXCCSUW2"
      "3YEA57eGNDrs1PIZXRvLrjyJCiBE-0Iiq74MgHSG6usBK21wks8VOGyIy3qRkz-LcmgLX9ZB1lA";

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=2554515600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + encrypted_id_token + ";path=/;Max-Age=0;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=1200;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", id_token, "some-refresh-token",
                                   std::chrono::seconds(600));
}

/**
 * Scenario: The Oauth filter receives the id token without exp claim.
 *           This should never happen as the id token is a JWT with required exp claim per OpenID
 * Connect 1.0 specification.
 *
 * Expected behavior: The age of the cookie with id token is equal to the access token expiry.
 */

TEST_F(OAuth2Test, OAuthAccessTokenSucessWithTokensNoExpClaimInIdToken) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY /* encoded_body_type */,
                 1200 /* default_refresh_token_expires_in */));
  TestScopedRuntime scoped_runtime;
  oauthHMAC = "CU0eIzpTJSD/LFOVPaH7ypOQqqBvh4s6Tin3ip9rajk=;";
  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  // host_ must be set, which is guaranteed (ASAN).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };
  filter_->decodeHeaders(request_headers, false);

  const std::string id_token =
      "eyJhbGciOiJIUzI1NiJ9."
      "eyJSb2xlIjoiQWRtaW4iLCJJc3N1ZXIiOiJJc3N1ZXIiLCJVc2VybmFtZSI6IkphdmFJblVzZSIsImlhdCI6MTcwODA2"
      "NDcyOH0.92H-X2Oa4ECNmFLZBWBHP0BJyEHDprLkEIc2JBJYwkI";
  const std::string encrypted_id_token =
      "Fc1bBwAAAAAVzVsHAAAAANmnPnluIb9exn3WlbkgaDE7Qej3gaQyBPqvzoNiSVn8-sv2lmZF7nT3OVnBe7X-KK-"
      "jOOVaiHesGNEsPt5F0CmkMytmf-t0VMASmnC8FhgnCsRkf2XHL_"
      "z18YGJTvbHgc6QDdKUDwGuMTL048BdQYelXZ9nwtNchSkbZIa8yUf5wrZtEvFpOzE-brHaI3LOWmHaQ27h_"
      "lm5eH0qKwMy_jXZMXhxzO_-Rrz9XBlVwIMP";

  // Expected response after the callback is complete.
  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + encrypted_id_token + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=1200;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", id_token, "some-refresh-token",
                                   std::chrono::seconds(600));
}

TEST_F(OAuth2Test, OAuthBearerTokenFlowFromHeader) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/test?role=bearer"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::CustomHeaders::get().Authorization.get(), "Bearer xyz-header-token"},
  };

  // Fail the validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, OAuthBearerTokenFlowFromQueryParameters) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/test?role=bearer&token=xyz-queryparam-token"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Fail the validation.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

TEST_F(OAuth2Test, CookieValidatorInTransition) {
  Http::TestRequestHeaderMapImpl request_headers_base64only{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthExpires=1600"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(), "IdToken=" + TEST_ENCRYPTED_ID_TOKEN},
      {Http::Headers::get().Cookie.get(), "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN},
      {Http::Headers::get().Cookie.get(), "OauthHMAC=eK7Kw2VqlnZJiz93KTnZqUar3ajNAe+ubmosGFkyL4I="},
  };

  auto cookie_validator = std::make_shared<OAuth2CookieValidator>(
      test_time_,
      CookieNames{"BearerToken", "OauthHMAC", "OauthExpires", "IdToken", "RefreshToken",
                  "OauthNonce", "CodeVerifier"},
      "");
  cookie_validator->setParams(request_headers_base64only, "mock-secret");
  EXPECT_TRUE(cookie_validator->hmacIsValid());

  Http::TestRequestHeaderMapImpl request_headers_hexbase64{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthExpires=1600"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(), "IdToken=" + TEST_ENCRYPTED_ID_TOKEN},
      {Http::Headers::get().Cookie.get(), "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "OauthHMAC="
       "NzhhZWNhYzM2NTZhOTY3NjQ5OGIzZjc3MjkzOWQ5YTk0NmFiZGRhOGNkMDFlZmFlNmU2YTJjMTg1OTMyMmY4Mg=="},
  };
  cookie_validator->setParams(request_headers_hexbase64, "mock-secret");

  EXPECT_TRUE(cookie_validator->hmacIsValid());
}

// - The filter receives the initial request
// - The filter redirects a user to the authorization endpoint
// - The filter receives the callback request from the authorization endpoint
// - The filter gets a bearer and refresh tokens from the authorization endpoint
// - The filter redirects a user to the user agent with actual authorization data
// - The filter receives an other request when a bearer token is expired
// - The filter tries to update a bearer token via the refresh token instead of redirect user to the
// authorization endpoint
// - The filter gets a new bearer and refresh tokens via the current refresh token
// - The filter continues to handler the request without redirection to the user agent
TEST_F(OAuth2Test, OAuthTestFullFlowWithUseRefreshToken) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */));
  // First construct the initial request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl first_request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // This is the immediate response - a redirect to the auth cluster.
  Http::TestResponseHeaderMapImpl first_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE + "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  // Fail the validation to trigger the OAuth flow.

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

  // Check that the redirect includes the escaped parameter characters, '?', '&' and '='.
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&first_response_headers), true));

  // This represents the beginning of the OAuth filter.
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(first_request_headers, false));

  // This represents the callback request from the authorization server.
  Http::TestRequestHeaderMapImpl second_request_headers{
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Deliberately fail the HMAC validation check.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));

  // Invoke the callback logic. As a side effect, state_ will be populated.
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(second_request_headers, false));

  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(config_->clusterName(), "auth.example.com");

  // Expected response after the callback & validation is complete - verifying we kept the
  // state and method of the original request, including the query string parameters.
  Http::TestRequestHeaderMapImpl second_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "fV62OgLipChTQQC3UFgDp+l5sCiSb3zt7nCoJiVivWw=;"
                                             "path=/;Max-Age=;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(), "OauthExpires=;path=/;Max-Age=;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(),
       "https://traffic.example.com/original_path?var1=1&var2=2"},
  };

  EXPECT_CALL(decoder_callbacks_,
              encodeHeaders_(HeaderMapEqualRef(&second_response_headers), true));

  filter_->finishGetAccessTokenFlow();

  // the third request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl third_request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken(legit_refresh_token, TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(third_request_headers, false));

  EXPECT_CALL(decoder_callbacks_, continueDecoding());

  filter_->finishRefreshAccessTokenFlow();
  EXPECT_EQ(1, config_->stats().oauth_refreshtoken_success_.value());
  EXPECT_EQ(2, config_->stats().oauth_success_.value());
}

TEST_F(OAuth2Test, OAuthTestRefreshAccessTokenSuccess) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */));
  // First construct the initial request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl first_request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  // Fail the validation to trigger the OAuth flow with trying to get the access token using by
  // refresh token.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken(legit_refresh_token, TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(first_request_headers, false));

  Http::TestResponseHeaderMapImpl redirect_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE +
           "resource=oauth2-resource&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com"},
  };

  // Check that the redirect includes the escaped parameter characters, '?', '&' and '='.
  EXPECT_CALL(decoder_callbacks_, continueDecoding());

  filter_->onRefreshAccessTokenSuccess("", "", "", std::chrono::seconds(10));

  EXPECT_EQ(1, config_->stats().oauth_refreshtoken_success_.value());
  EXPECT_EQ(1, config_->stats().oauth_success_.value());
}

TEST_F(OAuth2Test, OAuthTestRefreshAccessTokenFail) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */));
  // First construct the initial request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl first_request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  // Fail the validation to trigger the OAuth flow with trying to get the access token using by
  // refresh token.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken(legit_refresh_token, TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(first_request_headers, false));

  Http::TestResponseHeaderMapImpl redirect_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + ";path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE + "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  // Check that the redirect includes the escaped parameter characters, '?', '&' and '='.
  EXPECT_CALL(decoder_callbacks_,
              encodeHeaders_(HeaderMapEqualRef(&redirect_response_headers), true));

  filter_->onRefreshAccessTokenFailure();

  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(1, config_->stats().oauth_refreshtoken_failure_.value());
}

/**
 * Scenario: The OAuth filter refresh flow fails for a request that matches the
 * deny_redirect_matcher.
 *
 * Expected behavior: the filter should should return 401 Unauthorized response.
 */
TEST_F(OAuth2Test, AjaxRefreshDoesNotRedirect) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */));
  // First construct the initial request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl first_request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
      {"X-Requested-With", "XMLHttpRequest"},
  };

  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  // Fail the validation to trigger the OAuth flow with trying to get the access token using by
  // refresh token.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken(legit_refresh_token, TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(first_request_headers, false));

  // Unauthorized response is expected instead of 302 redirect.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));

  filter_->onRefreshAccessTokenFailure();

  EXPECT_EQ(0, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(1, config_->stats().oauth_refreshtoken_failure_.value());
  EXPECT_EQ(1, config_->stats().oauth_failure_.value());
}

TEST_F(OAuth2Test, OAuthTestSetCookiesAfterRefreshAccessToken) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */));

  const auto expires_at_s = DateUtil::nowToSeconds(test_time_.timeSystem()) - 10;

  // the third request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Cookie.get(), fmt::format("OauthExpires={}", expires_at_s)},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(), "OauthHMAC=dCu0otMcLoaGF73jrT+R8rGA0pnWyMgNf4+GivGrHEI="},
  };

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken(legit_refresh_token, TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers, false));

  EXPECT_CALL(decoder_callbacks_, continueDecoding());

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  const std::chrono::seconds expiredTime(10);
  filter_->updateTokens("access_code", "some-id-token", "some-refresh-token", expiredTime);

  filter_->finishRefreshAccessTokenFlow();

  Http::TestResponseHeaderMapImpl response_headers{};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));

  Http::TestResponseHeaderMapImpl expected_response_headers{
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "UzbL/bzvWEP8oaoPDfQrD0zu6zC6m0yBOowKx1Mdr6o=;"
                                             "path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(), "OauthExpires=10;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN + ";path=/;Max-Age=604800;secure;HttpOnly"},
  };

  EXPECT_THAT(response_headers, HeaderMapEqualRef(&expected_response_headers));

  auto cookies = Http::Utility::parseCookies(request_headers);
  EXPECT_EQ(cookies.at("BearerToken"), "access_code");
  EXPECT_EQ(cookies.at("IdToken"), "some-id-token");

  // OAuth flow cookies should be removed before forwarding the request
  EXPECT_THAT(cookies, UnorderedElementsAre(Key("BearerToken"), Key("IdToken")));
}

// When a refresh flow succeeds, but a new refresh token isn't received from the OAuth server, the
// previously received refresh token should be set in the response cookies.
TEST_F(OAuth2Test, OAuthTestSetCookiesAfterRefreshAccessTokenNoNewRefreshToken) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */));

  const auto expires_at_s = DateUtil::nowToSeconds(test_time_.timeSystem()) - 10;

  std::string legit_refresh_token = "legit_refresh_token";
  std::string encrypted_refresh_token =
      "Fc1bBwAAAAAVzVsHAAAAAOh8bHz59OyZPtKMgiX5FWJMyTXqsPjbf1j-Ao8fn1tb";
  // the third request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Cookie.get(), fmt::format("OauthExpires={}", expires_at_s)},
      {Http::Headers::get().Cookie.get(), fmt::format("RefreshToken={}", encrypted_refresh_token)},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(), "OauthHMAC=dCu0otMcLoaGF73jrT+R8rGA0pnWyMgNf4+GivGrHEI="},
  };

  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken(legit_refresh_token, TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers, false));

  EXPECT_CALL(decoder_callbacks_, continueDecoding());

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  const std::chrono::seconds expiredTime(10);
  filter_->updateTokens("access_code", "some-id-token", "", expiredTime);

  filter_->finishRefreshAccessTokenFlow();

  Http::TestResponseHeaderMapImpl response_headers{};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));

  Http::TestResponseHeaderMapImpl expected_response_headers{
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "xQCNvPMLwq3rF1dB/mSwyVz7kcIZai8pD8rS5SNLgRU=;"
                                             "path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(), "OauthExpires=10;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN + ";path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       fmt::format("RefreshToken={};path=/;Max-Age=604800;secure;HttpOnly",
                   encrypted_refresh_token)},
  };

  EXPECT_THAT(response_headers, HeaderMapEqualRef(&expected_response_headers));

  auto cookies = Http::Utility::parseCookies(request_headers);
  EXPECT_EQ(cookies.at("BearerToken"), "access_code");
  EXPECT_EQ(cookies.at("IdToken"), "some-id-token");

  // OAuth flow cookies should be removed before forwarding the request
  EXPECT_THAT(cookies, UnorderedElementsAre(Key("BearerToken"), Key("IdToken")));
}

TEST_F(OAuth2Test, OAuthTestSetCookiesAfterRefreshAccessTokenWithBasicAuth) {
  init(getConfig(true /* forward_bearer_token */, true /* use_refresh_token */,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_BASIC_AUTH
                 /* authType */));

  // 1. Test sending a request with expired tokens.
  // Set the expiration time to 10 seconds in the past to simulate token expiration.
  const auto expires_at_s = DateUtil::nowToSeconds(test_time_.timeSystem()) - 10;

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Cookie.get(), fmt::format("OauthExpires={}", expires_at_s)},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(), "OauthHMAC=dCu0otMcLoaGF73jrT+R8rGA0pnWyMgNf4+GivGrHEI="},
      {Http::Headers::get().Cookie.get(), "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN},
  };

  std::string legit_refresh_token{"some-refresh-token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  // Filter should refresh the tokens using the refresh token because the tokens are expired and a
  // refresh token is available.
  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken(legit_refresh_token, TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::BasicAuth));

  // Filter should stop iteration because the tokens are expired.
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers, false));

  // 2. Test refresh flow succeeds.
  // The new tokens received from the refresh flow.
  const std::string access_token = "accessToken";
  const std::string id_token = "idToken";
  const std::string refresh_token = "refreshToken";
  const std::string encrypted_id_token = "Fc1bBwAAAAAVzVsHAAAAAPD4z8oLeVyvkfTcl_cw198";
  const std::string encrypted_access_token = "Fc1bBwAAAAAVzVsHAAAAAGUINzc06x19yQYjN4Kb-YA";
  const std::string encrypted_refresh_token = "Fc1bBwAAAAAVzVsHAAAAACWUO4LpH2VJBN_6jSUWDPg";

  // Filter should continue decoding because the tokens are refreshed.
  EXPECT_CALL(decoder_callbacks_, continueDecoding());

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));
  const std::chrono::seconds expiredTime(10);
  filter_->updateTokens(access_token, id_token, refresh_token, expiredTime);

  filter_->finishRefreshAccessTokenFlow();

  Http::TestResponseHeaderMapImpl response_headers{};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response_headers, false));

  Http::TestResponseHeaderMapImpl expected_response_headers{
      {Http::Headers::get().SetCookie.get(), "OauthHMAC="
                                             "OYnODPsSGabEpZ2LAiPxyjAFgN/7/5Xg24G7jUoUbyI=;"
                                             "path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(), "OauthExpires=10;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + encrypted_access_token + ";path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + encrypted_id_token + ";path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + encrypted_refresh_token + ";path=/;Max-Age=604800;secure;HttpOnly"},
  };

  // Test the response headers are set correctly with the new tokens.
  EXPECT_THAT(response_headers, HeaderMapEqualRef(&expected_response_headers));

  // Test the request headers are updated with the new tokens.
  auto cookies = Http::Utility::parseCookies(request_headers);
  EXPECT_EQ(cookies.at("BearerToken"), "accessToken");
  EXPECT_EQ(cookies.at("IdToken"), "idToken");

  // OAuth flow cookies should be removed before forwarding the request
  EXPECT_THAT(cookies, UnorderedElementsAre(Key("BearerToken"), Key("IdToken")));
}

// Test all cookies with STRICT SameSite
TEST_F(OAuth2Test, AllCookiesStrictSameSite) {
  using SameSite = envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite;
  init(getConfig(true, true,
                 envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false, SameSite::CookieConfig_SameSite_STRICT,
                 SameSite::CookieConfig_SameSite_STRICT, SameSite::CookieConfig_SameSite_STRICT,
                 SameSite::CookieConfig_SameSite_STRICT, SameSite::CookieConfig_SameSite_STRICT,
                 SameSite::CookieConfig_SameSite_STRICT, SameSite::CookieConfig_SameSite_STRICT));
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  TestScopedRuntime scoped_runtime;
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";path=/;Max-Age=604800;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  filter_->decodeHeaders(request_headers, false);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

// Test all cookies with NONE SameSite
TEST_F(OAuth2Test, AllCookiesNoneSameSite) {
  using SameSite = envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite;
  init(getConfig(true, true,
                 envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_NONE));
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  TestScopedRuntime scoped_runtime;
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly;SameSite=None"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly;SameSite=None"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=None"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly;SameSite=None"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";path=/;Max-Age=604800;secure;HttpOnly;SameSite=None"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  filter_->decodeHeaders(request_headers, false);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

// Test all cookies with LAX SameSite
TEST_F(OAuth2Test, AllCookiesLaxSameSite) {
  using SameSite = envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite;
  init(getConfig(true, true,
                 envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false, SameSite::CookieConfig_SameSite_LAX,
                 SameSite::CookieConfig_SameSite_LAX, SameSite::CookieConfig_SameSite_LAX,
                 SameSite::CookieConfig_SameSite_LAX, SameSite::CookieConfig_SameSite_LAX,
                 SameSite::CookieConfig_SameSite_LAX, SameSite::CookieConfig_SameSite_LAX));
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  TestScopedRuntime scoped_runtime;
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";path=/;Max-Age=604800;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  filter_->decodeHeaders(request_headers, false);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

// Test mixed SameSite configurations with some disabled
TEST_F(OAuth2Test, MixedCookieSameSiteWithDisabled) {
  using SameSite = envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite;
  init(getConfig(true, true,
                 envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false, SameSite::CookieConfig_SameSite_STRICT,
                 SameSite::CookieConfig_SameSite_LAX, SameSite::CookieConfig_SameSite_DISABLED,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_STRICT,
                 SameSite::CookieConfig_SameSite_DISABLED, SameSite::CookieConfig_SameSite_LAX));
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  TestScopedRuntime scoped_runtime;
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN + ";path=/;Max-Age=600;secure;HttpOnly;SameSite=None"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";path=/;Max-Age=604800;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  filter_->decodeHeaders(request_headers, false);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

// Test mixed SameSite configurations without disabled
TEST_F(OAuth2Test, MixedCookieSameSiteWithoutDisabled) {
  using SameSite = envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite;
  init(getConfig(true, true,
                 envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false, SameSite::CookieConfig_SameSite_STRICT,
                 SameSite::CookieConfig_SameSite_LAX, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_STRICT, SameSite::CookieConfig_SameSite_LAX,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_LAX));
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  TestScopedRuntime scoped_runtime;
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly;SameSite=None"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";path=/;Max-Age=604800;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  filter_->decodeHeaders(request_headers, false);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

// Test all cookies with Partitioned attribute enabled (requires SameSite=None for third-party
// context)
TEST_F(OAuth2Test, AllCookiesPartitioned) {
  using SameSite = envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite;
  init(getConfig(true, true,
                 envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_NONE, 0, 0,
                 false, "", "", "", "", "", "", "", true /* bearer_partitioned */,
                 true /* hmac_partitioned */, true /* expires_partitioned */,
                 true /* id_token_partitioned */, true /* refresh_token_partitioned */,
                 true /* nonce_partitioned */, true /* code_verifier_partitioned */));
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  TestScopedRuntime scoped_runtime;
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";path=/;Max-Age=604800;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  filter_->decodeHeaders(request_headers, false);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

// Test mixed Partitioned configurations - only some cookies have Partitioned
TEST_F(OAuth2Test, MixedCookiesPartitioned) {
  using SameSite = envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite;
  init(getConfig(true, true,
                 envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_LAX,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_NONE,
                 SameSite::CookieConfig_SameSite_NONE, SameSite::CookieConfig_SameSite_NONE, 0, 0,
                 false, "", "", "", "", "", "", "", true /* bearer_partitioned */,
                 true /* hmac_partitioned */, false /* expires_partitioned */,
                 true /* id_token_partitioned */, true /* refresh_token_partitioned */,
                 false /* nonce_partitioned */, false /* code_verifier_partitioned */));
  oauthHMAC = "4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;";
  TestScopedRuntime scoped_runtime;
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=" + oauthHMAC + "path=/;Max-Age=600;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";path=/;Max-Age=604800;secure;HttpOnly;SameSite=None;Partitioned"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };

  filter_->decodeHeaders(request_headers, false);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  filter_->onGetAccessTokenSuccess("access_code", "some-id-token", "some-refresh-token",
                                   std::chrono::seconds(600));
}

TEST_F(OAuth2Test, CSRFSameSiteWithCookieDomain) {
  using SameSite = envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite;
  init(getConfig(true, true,
                 envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, true, false, false, SameSite::CookieConfig_SameSite_DISABLED,
                 SameSite::CookieConfig_SameSite_DISABLED, SameSite::CookieConfig_SameSite_DISABLED,
                 SameSite::CookieConfig_SameSite_DISABLED, SameSite::CookieConfig_SameSite_DISABLED,
                 SameSite::CookieConfig_SameSite_STRICT, SameSite::CookieConfig_SameSite_LAX));
  // First construct the initial request to the oauth filter with URI parameters.
  Http::TestRequestHeaderMapImpl first_request_headers{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // This is the immediate response - a redirect to the auth cluster.
  Http::TestResponseHeaderMapImpl first_response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN +
           ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=" + TEST_CSRF_TOKEN +
           ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER +
           ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().Location.get(),
       "https://auth.example.com/oauth/"
       "authorize/?client_id=" +
           TEST_CLIENT_ID + "&code_challenge=" + TEST_CODE_CHALLENGE +
           "&code_challenge_method=S256" +
           "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
           "&response_type=code"
           "&scope=" +
           TEST_ENCODED_AUTH_SCOPES + "&state=" + TEST_ENCODED_STATE + "&resource=oauth2-resource" +
           "&resource=http%3A%2F%2Fexample.com"
           "&resource=https%3A%2F%2Fexample.com%2Fsome%2Fpath%252F..%252F%2Futf8%C3%83%3Bfoo%3Dbar%"
           "3Fvar1%3D1%26var2%3D2"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&first_response_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(first_request_headers, false));
}

// Ensure that the token cookies are deleted when the tokens are cleared
TEST_F(OAuth2Test, CookiesDeletedWhenTokensCleared) {
  // Initialize with use_refresh_token set to false
  init(getConfig(true /* forward_bearer_token */, false /* use_refresh_token */));

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(),
       "OauthHMAC=4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ=;path=/"
       ";Max-Age=600;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().Cookie.get(),
       "OauthExpires=1600;path=/;Max-Age=600;secure;HttpOnly;SameSite=None"},
      {Http::Headers::get().Cookie.get(),
       "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().Cookie.get(),
       "IdToken=" + TEST_ENCRYPTED_ID_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
      {Http::Headers::get().Cookie.get(),
       "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN +
           ";path=/;Max-Age=604800;secure;HttpOnly;SameSite=Lax"},
      {Http::Headers::get().Cookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN +
           ";path=/;Max-Age=600;secure;HttpOnly;SameSite=Strict"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));

  // Expect to clear the headers
  Http::TestResponseHeaderMapImpl response_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthHMAC=8p68j+W60Z7OJUXYNYpVQfkb+XRUm01bM0M/xzTRVBU=;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(), "OauthExpires=10;path=/;Max-Age=10;secure;HttpOnly"},
      {Http::Headers::get().SetCookie.get(),
       "BearerToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "IdToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "RefreshToken=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT"},
      {Http::Headers::get().Location.get(), ""},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  const std::chrono::seconds expiredTime(10);
  filter_->onGetAccessTokenSuccess("", "", "", expiredTime);
}

// Ensure that the token cookies are decrypted before forwarding the request
TEST_F(OAuth2Test, CookiesDecryptedBeforeForwarding) {
  // Initialize with use_refresh_token set to false
  init(getConfig(true /* forward_bearer_token */));

  // Set SystemTime to a fixed point so we get consistent HMAC encodings between test runs.
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthHMAC=4TKyxPV/F7yyvr0XgJ2bkWFOc8t4IOFen1k29b84MAQ="},
      {Http::Headers::get().Cookie.get(), "OauthExpires=1600"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(), "IdToken=" + TEST_ENCRYPTED_ID_TOKEN},
      {Http::Headers::get().Cookie.get(), "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
  };

  // cookie-validation mocking
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  // return reference mocking
  std::string access_token{"access_code"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(access_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // Expect the request headers to be updated with the decrypted tokens
  auto cookies = Http::Utility::parseCookies(request_headers);
  EXPECT_EQ(cookies.at("BearerToken"), "access_code");
  EXPECT_EQ(cookies.at("IdToken"), "some-id-token");

  // OAuth flow cookies should be removed before forwarding the request
  EXPECT_THAT(cookies, UnorderedElementsAre(Key("BearerToken"), Key("IdToken")));
}

// Verifies that requests matching the pass_through_matcher configuration are not modified by the
// filter. The request headers and cookies remain unchanged, and only the oauth_passthrough metric
// is incremented. This ensures correct behavior when the filter is configured to skip processing
// for specific requests.
TEST_F(OAuth2Test, RequestIsUnchangedWhenPassThroughMatcherMatches) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Options},
      {Http::Headers::get().Cookie.get(), "OauthHMAC=some_oauth_hmac_value"},
      {Http::Headers::get().Cookie.get(), "OauthExpires=some_oauth_expires_value"},
      {Http::Headers::get().Cookie.get(), "RefreshToken=some_refresh_token_value"},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=some_oauth_nonce_value"},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=some_code_verifier_value"}};

  Http::TestRequestHeaderMapImpl expected_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Options},
      {Http::Headers::get().Cookie.get(), "OauthHMAC=some_oauth_hmac_value"},
      {Http::Headers::get().Cookie.get(), "OauthExpires=some_oauth_expires_value"},
      {Http::Headers::get().Cookie.get(), "RefreshToken=some_refresh_token_value"},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=some_oauth_nonce_value"},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=some_code_verifier_value"}};

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(request_headers, expected_headers);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_passthrough").value(), 1);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 0);
}

TEST_F(OAuth2Test, RouteSpecificConfigOverridesGlobalConfig) {
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config route_proto;
  auto* endpoint = route_proto.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  route_proto.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  route_proto.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  route_proto.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  route_proto.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  auto* route_matcher = route_proto.add_pass_through_matcher();
  route_matcher->set_name(":method");
  route_matcher->mutable_string_match()->set_exact(Http::Headers::get().MethodValues.Get);
  auto* credentials = route_proto.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  auto secret_reader = std::make_shared<MockSecretReader>();
  auto route_config = makeFilterConfig(route_proto, secret_reader).value();

  ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillByDefault(Return(route_config.get()));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/resource"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // The global config would process this GET request, so these expectations verify that the
  // route-specific pass-through matcher took precedence and short-circuited the OAuth flow.
  EXPECT_CALL(*validator_, setParams(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(*oauth_client_, asyncRefreshAccessToken(_, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(scope_.counterFromString("test.oauth_passthrough").value(), 1);
}

TEST_F(OAuth2Test, EmptyRouteSpecificConfigOverridesGlobalConfig) {
  init(nullptr);

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/resource"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig()).WillByDefault(Return(nullptr));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(*oauth_client_, asyncRefreshAccessToken(_, _, _, _)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: A malicious client sends x-envoy-oauth-status and x-envoy-oauth-failure-reason
 * headers on a request that matches pass_through_matcher (OPTIONS method).
 *
 * Expected behavior: The injected headers should be sanitized even on pass-through requests,
 * since sanitization happens before the pass_through_matcher check.
 */
TEST_F(OAuth2Test, SanitizeInjectedOAuthStatusHeadersOnPassThroughPath) {
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Options},
      // Malicious client trying to inject OAuth status headers on a pass-through request
      {"x-envoy-oauth-status", "injected-success"},
      {"x-envoy-oauth-failure-reason", "injected-reason"},
  };

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // Verify the injected headers were sanitized even though the request was passed through
  EXPECT_TRUE(request_headers.get(OAuth2Headers::get().OAuthStatus).empty());
  EXPECT_TRUE(request_headers.get(OAuth2Headers::get().OAuthFailureReason).empty());

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_passthrough").value(), 1);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
}

// Verify cookie prefixes "__Secure-" and "__Host-" cause addition of the "Secure" attribute at
// signout.
TEST_F(OAuth2Test, SecureAttributeAddedForSecureCookiePrefixesOnSignout) {
  auto make_config =
      [&](absl::string_view prefix) -> envoy::extensions::filters::http::oauth2::v3::OAuth2Config {
    envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
    auto* endpoint = p.mutable_token_endpoint();
    endpoint->set_cluster("auth.example.com");
    endpoint->set_uri("auth.example.com/_oauth");
    p.set_authorization_endpoint("https://auth2.example.com/oauth/authorize/");
    p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
    p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
    auto* credentials = p.mutable_credentials();
    credentials->set_client_id(TEST_CLIENT_ID);
    credentials->mutable_token_secret()->set_name("secret");
    credentials->mutable_hmac_secret()->set_name("hmac");
    auto* cookie_names = credentials->mutable_cookie_names();
    cookie_names->set_oauth_hmac(absl::StrCat(prefix, "OauthHMAC"));
    cookie_names->set_bearer_token(absl::StrCat(prefix, "BearerToken"));
    cookie_names->set_oauth_expires(absl::StrCat(prefix, "OauthExpires"));
    cookie_names->set_id_token(absl::StrCat(prefix, "IdToken"));
    cookie_names->set_refresh_token(absl::StrCat(prefix, "RefreshToken"));
    cookie_names->set_oauth_nonce(absl::StrCat(prefix, "OauthNonce"));
    cookie_names->set_code_verifier(absl::StrCat(prefix, "CodeVerifier"));

    auto* matcher = p.add_pass_through_matcher();
    matcher->set_name(":method");
    matcher->mutable_string_match()->set_exact("OPTIONS");

    return p;
  };

  auto run_test_with_prefix = [&](absl::string_view prefix, bool expect_secure) {
    auto p = make_config(prefix);
    auto secret_reader = std::make_shared<MockSecretReader>();
    init(makeFilterConfig(p, secret_reader).value());

    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
        .WillOnce([&](Http::ResponseHeaderMap& passed_headers, bool) {
          EXPECT_EQ(passed_headers.get(Http::Headers::get().SetCookie).size(), 5);
          const auto& cookie_str =
              passed_headers.get(Http::Headers::get().SetCookie)[0]->value().getStringView();
          if (expect_secure) {
            EXPECT_THAT(cookie_str, testing::HasSubstr("; Secure"));
          } else {
            EXPECT_THAT(cookie_str, testing::Not(testing::HasSubstr("; Secure")));
          }
        });
    auto request_headers = Http::TestRequestHeaderMapImpl{
        {Http::Headers::get().Host.get(), "traffic.example.com"},
        {Http::Headers::get().Path.get(), "/_signout"},
        {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
    };
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers, false));
  };

  run_test_with_prefix("__Secure-", true);
  run_test_with_prefix("__Host-", true);
  run_test_with_prefix("", false);
}

// Test that custom cookie paths work correctly.
TEST_F(OAuth2Test, OAuthTestCustomCookiePaths) {
  // Initialize with different paths: CSRF cookies on /auth/callback, session cookies on /app.
  init(getConfig(true, true,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 0, 0, false,
                 "/app",           // bearer_token_path
                 "/app",           // hmac_path
                 "/app",           // expires_path
                 "/app",           // id_token_path
                 "/app",           // refresh_token_path
                 "/auth/callback", // nonce_path (CSRF cookie)
                 "/auth/callback"  // code_verifier_path
                 ));

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(0)));

  // Helper lambda to extract Set-Cookie headers from response.
  auto extract_cookies = [](const Http::TestResponseHeaderMapImpl& headers) {
    std::vector<std::string> cookies;
    headers.iterate([&cookies](const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
      if (header.key().getStringView() == Http::Headers::get().SetCookie.get()) {
        cookies.push_back(std::string(header.value().getStringView()));
      }
      return Http::HeaderMap::Iterate::Continue;
    });
    return cookies;
  };

  // Phase 1: Test redirect phase.
  // We make sure that nonce and code_verifier cookies should have /auth/callback path.
  {
    Http::TestRequestHeaderMapImpl request_headers{
        {Http::Headers::get().Path.get(), "/test"},
        {Http::Headers::get().Host.get(), "traffic.example.com"},
        {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
        {Http::Headers::get().Scheme.get(), "https"},
    };

    EXPECT_CALL(*validator_, setParams(_, _));
    EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
    EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(false));

    Http::TestResponseHeaderMapImpl response_headers;
    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
        .WillOnce([&response_headers](Http::ResponseHeaderMap& headers, bool) {
          response_headers = Http::TestResponseHeaderMapImpl(headers);
        });

    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers, false));

    auto cookies = extract_cookies(response_headers);
    bool found_nonce = false, found_code_verifier = false;
    for (const auto& cookie : cookies) {
      if (cookie.find("OauthNonce.00000000075bcd15=") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr(";path=/auth/callback;"))
            << "OauthNonce should have path=/auth/callback, got: " << cookie;
        found_nonce = true;
      }
      if (cookie.find("CodeVerifier.00000000075bcd15=") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr(";path=/auth/callback;"))
            << "CodeVerifier should have path=/auth/callback, got: " << cookie;
        found_code_verifier = true;
      }
    }
    EXPECT_TRUE(found_nonce) << "OauthNonce cookie not found.";
    EXPECT_TRUE(found_code_verifier) << "CodeVerifier cookie not found.";
  }

  // Phase 2: Test token callback. Session cookies should have /app path.
  // Reinitialize filter for the callback phase.
  init(getConfig(true, true,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 0, 0, false, "/app", "/app", "/app", "/app", "/app", "/auth/callback",
                 "/auth/callback"));
  {
    Http::TestRequestHeaderMapImpl callback_headers{
        {Http::Headers::get().Path.get(), "/_oauth?code=auth_code&state=" + TEST_ENCODED_STATE},
        {Http::Headers::get().Host.get(), "traffic.example.com"},
        {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
        {Http::Headers::get().Scheme.get(), "https"},
        {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
        {Http::Headers::get().Cookie.get(),
         "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
    };

    EXPECT_CALL(*validator_, setParams(_, _));
    EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
    EXPECT_CALL(*oauth_client_, asyncGetAccessToken(_, _, _, _, _, _));

    EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
              filter_->decodeHeaders(callback_headers, false));

    Http::TestResponseHeaderMapImpl response_headers;
    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
        .WillOnce([&response_headers](Http::ResponseHeaderMap& headers, bool) {
          response_headers = Http::TestResponseHeaderMapImpl(headers);
        });

    filter_->onGetAccessTokenSuccess("access_token", "id_token", "refresh_token",
                                     std::chrono::seconds(10));

    auto cookies = extract_cookies(response_headers);
    bool found_hmac = false, found_bearer = false, found_expires = false;
    for (const auto& cookie : cookies) {
      if (cookie.find("OauthHMAC=") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr(";path=/app;"))
            << "OauthHMAC should have path=/app, got: " << cookie;
        found_hmac = true;
      }
      if (cookie.find("BearerToken=") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr(";path=/app;"))
            << "BearerToken should have path=/app, got: " << cookie;
        found_bearer = true;
      }
      if (cookie.find("OauthExpires=") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr(";path=/app;"))
            << "OauthExpires should have path=/app, got: " << cookie;
        found_expires = true;
      }
    }
    EXPECT_TRUE(found_hmac) << "OauthHMAC cookie not found.";
    EXPECT_TRUE(found_bearer) << "BearerToken cookie not found.";
    EXPECT_TRUE(found_expires) << "OauthExpires cookie not found.";
  }

  // Phase 3: Test signout. Cookie deletion should use the configured paths.
  // Reinitialize filter for the signout phase.
  init(getConfig(true, true,
                 ::envoy::extensions::filters::http::oauth2::v3::OAuth2Config_AuthType::
                     OAuth2Config_AuthType_URL_ENCODED_BODY,
                 0, false, false, false, false, false,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 ::envoy::extensions::filters::http::oauth2::v3::CookieConfig_SameSite::
                     CookieConfig_SameSite_DISABLED,
                 0, 0, false, "/app", "/app", "/app", "/app", "/app", "/auth/callback",
                 "/auth/callback"));
  {
    Http::TestRequestHeaderMapImpl signout_headers{
        {Http::Headers::get().Path.get(), "/_signout"},
        {Http::Headers::get().Host.get(), "traffic.example.com"},
        {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
        {Http::Headers::get().Scheme.get(), "https"},
        {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=csrf_token"},
        {Http::Headers::get().Cookie.get(), "CodeVerifier.00000000075bcd15=code_verifier"},
    };

    Http::TestResponseHeaderMapImpl response_headers;
    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
        .WillOnce([&response_headers](Http::ResponseHeaderMap& headers, bool) {
          response_headers = Http::TestResponseHeaderMapImpl(headers);
        });

    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(signout_headers, false));

    auto cookies = extract_cookies(response_headers);
    bool found_hmac_delete = false, found_nonce_delete = false, found_code_verifier_delete = false,
         found_expires_delete = false;
    for (const auto& cookie : cookies) {
      if (cookie.find("OauthHMAC=deleted") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr("path=/app"))
            << "OauthHMAC deletion should have path=/app, got: " << cookie;
        found_hmac_delete = true;
      }
      if (cookie.find("OauthExpires=deleted") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr("path=/app"))
            << "OauthExpires deletion should have path=/app, got: " << cookie;
        found_expires_delete = true;
      }
      if (cookie.find("OauthNonce.00000000075bcd15=deleted") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr("path=/auth/callback"))
            << "OauthNonce deletion should have path=/auth/callback, got: " << cookie;
        found_nonce_delete = true;
      }
      if (cookie.find("CodeVerifier.00000000075bcd15=deleted") != std::string::npos) {
        EXPECT_THAT(cookie, HasSubstr("path=/auth/callback"))
            << "CodeVerifier deletion should have path=/auth/callback, got: " << cookie;
        found_code_verifier_delete = true;
      }
    }
    EXPECT_TRUE(found_hmac_delete) << "OauthHMAC deletion cookie not found.";
    EXPECT_TRUE(found_expires_delete) << "OauthExpires deletion cookie not found.";
    EXPECT_TRUE(found_nonce_delete) << "OauthNonce deletion cookie not found.";
    EXPECT_TRUE(found_code_verifier_delete) << "CodeVerifier deletion cookie not found.";
  }
}

/**
 * Scenario: Request to /allowfailed path with no OAuth cookies at all.
 *
 * Expected behavior: Since there are no cookies and the path matches allow_failed_matcher,
 * the filter should not redirect to OAuth server and should continue to upstream as
 * unauthenticated.
 */
TEST_F(OAuth2Test, AllowFailedWithNoCookies) {
  init(getConfig());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/allowfailed/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // Should NOT redirect or send local reply
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // Verify the headers were added
  EXPECT_EQ(request_headers.get(OAuth2Headers::get().OAuthStatus)[0]->value().getStringView(),
            "failed");
  EXPECT_FALSE(request_headers.get(OAuth2Headers::get().OAuthFailureReason).empty());

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_allow_failed_passthrough").value(), 1);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
}

/**
 * Scenario: Request to /allowfailed path with invalid refresh token. Token endpoint is available
 * and async refresh is attempted, but the token endpoint rejects the refresh token.
 *
 * Expected behavior: After the async refresh failure callback, since the path matches
 * allow_failed_matcher, the filter should continue to upstream as unauthenticated.
 */
TEST_F(OAuth2Test, AllowFailedWithInvalidRefreshTokenAsyncFailure) {
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */));

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/allowfailed/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthExpires=123"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "OauthHMAC="
       "ZTRlMzU5N2Q4ZDIwZWE5ZTU5NTg3YTU3YTcxZTU0NDFkMzY1ZTc1NjMyODYyMj"
       "RlNjMxZTJmNTZkYzRmZTM0ZQ===="},
      {Http::Headers::get().Cookie.get(), "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  // Mock asyncRefreshAccessToken to succeed (async work starts)
  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken("legit_refresh_token", TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));

  // Filter should stop and wait for async response
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers, false));

  // Now simulate the async failure callback from token endpoint.
  // onRefreshAccessTokenFailure() returns Continue; the caller (handleRefreshTokenFailure in
  // oauth_client) is responsible for calling continueDecoding() when is_request_dispatched=true.
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->onRefreshAccessTokenFailure());

  // Verify the headers were added
  EXPECT_EQ(request_headers.get(OAuth2Headers::get().OAuthStatus)[0]->value().getStringView(),
            "failed");
  EXPECT_FALSE(request_headers.get(OAuth2Headers::get().OAuthFailureReason).empty());

  // Verify OAuth token and flow cookies were removed
  auto cookies = Http::Utility::parseCookies(request_headers);
  EXPECT_THAT(cookies, UnorderedElementsAre());

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_allow_failed_passthrough").value(), 1);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_refreshtoken_failure").value(), 1);
}

/**
 * Scenario: Request to /allowfailed path with refresh token cookie, but asyncRefreshAccessToken
 * fails synchronously (e.g. cluster not found).
 *
 * Expected behavior: Since asyncRefreshAccessToken fails synchronously (FailureContinue state)
 * and the path matches allow_failed_matcher, decodeHeaders returns Continue immediately.
 */
TEST_F(OAuth2Test, AllowFailedWithRefreshTokenSyncFailure) {
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */));

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/allowfailed/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthExpires=123"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "OauthHMAC="
       "ZTRlMzU5N2Q4ZDIwZWE5ZTU5NTg3YTU3YTcxZTU0NDFkMzY1ZTc1NjMyODYyMj"
       "RlNjMxZTJmNTZkYzRmZTM0ZQ===="},
      {Http::Headers::get().Cookie.get(), "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));

  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  // asyncRefreshAccessToken fails synchronously; getState() returns FailureContinue
  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken("legit_refresh_token", TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));
  EXPECT_CALL(*oauth_client_, getState())
      .WillOnce(Return(OAuth2Client::OAuthState::FailureContinue));

  // Filter should continue immediately (not wait for async)
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: OAuth callback where asyncGetAccessToken fails synchronously (e.g. cluster not
 * found).
 *
 * Expected behavior: Since asyncGetAccessToken fails synchronously (FailureStop state),
 * decodeHeaders returns StopIteration. The real error handling (e.g. sending 401) is done
 * inside asyncGetAccessToken before returning.
 */
TEST_F(OAuth2Test, OAuthCallbackGetAccessTokenSyncFailure) {
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // asyncGetAccessToken fails synchronously; getState() returns FailureStop
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));
  EXPECT_CALL(*oauth_client_, getState()).WillOnce(Return(OAuth2Client::OAuthState::FailureStop));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: AJAX request (matching deny_redirect_matcher) to /allowfailed path without valid
 * OAuth.
 *
 * Expected behavior: allow_failed_matcher takes precedence - request should continue as
 * unauthenticated rather than returning 401 (deny_redirect would normally return 401).
 */
TEST_F(OAuth2Test, AllowFailedMatcherTakesPrecedenceOverDenyRedirect) {
  init(getConfig());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/allowfailed/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Post},
      {Http::Headers::get().Scheme.get(), "https"},
      {"X-Requested-With", "XMLHttpRequest"}, // Matches deny_redirect_matcher
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // Should NOT return 401, should continue
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  EXPECT_EQ(request_headers.get(OAuth2Headers::get().OAuthStatus)[0]->value().getStringView(),
            "failed");

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_allow_failed_passthrough").value(), 1);
}

/**
 * Scenario: Request with injected OAuth status headers to test sanitization.
 * A malicious client sends x-envoy-oauth-status and x-envoy-oauth-failure-reason headers
 * in their request.
 *
 * Expected behavior: The filter should sanitize these headers to prevent header injection
 * attacks, similar to how it sanitizes the Authorization header.
 */
TEST_F(OAuth2Test, SanitizeInjectedOAuthStatusHeaders) {
  init(getConfig());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/anypath"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      // Malicious client trying to inject OAuth status headers
      {"x-envoy-oauth-status", "injected-success"},
      {"x-envoy-oauth-failure-reason", "injected-reason"},
  };

  // cookie-validation mocking - user is authenticated
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // Verify the injected headers were sanitized (removed)
  EXPECT_TRUE(request_headers.get(OAuth2Headers::get().OAuthStatus).empty());
  EXPECT_TRUE(request_headers.get(OAuth2Headers::get().OAuthFailureReason).empty());

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_failure").value(), 0);
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_success").value(), 1);
}

/**
 * Scenario: Request with injected OAuth status headers on allow_failed path.
 * Tests that sanitization occurs before the filter sets its own legitimate headers.
 *
 * Expected behavior: The injected headers should be removed, and only the filter's
 * legitimate headers should be present in the final request.
 */
TEST_F(OAuth2Test, SanitizeInjectedOAuthStatusHeadersOnAllowFailedPath) {
  init(getConfig());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/allowfailed/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      // Malicious client trying to inject fake success status
      {"x-envoy-oauth-status", "injected-success"},
      {"x-envoy-oauth-failure-reason", "injected-fake-reason"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // Verify only the legitimate "failed" status is present (not the injected "success")
  auto status_headers = request_headers.get(OAuth2Headers::get().OAuthStatus);
  EXPECT_EQ(status_headers.size(), 1);
  EXPECT_EQ(status_headers[0]->value().getStringView(), "failed");

  auto reason_headers = request_headers.get(OAuth2Headers::get().OAuthFailureReason);
  EXPECT_EQ(reason_headers.size(), 1);
  // Verify it's not the injected value
  EXPECT_NE(reason_headers[0]->value().getStringView(), "injected-fake-reason");

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_allow_failed_passthrough").value(), 1);
}

/**
 * Scenario: handleOAuthFailure is called on an allow-failed path.
 *
 * This tests the OAuth2Filter::handleOAuthFailure code path (lines 1467-1471), which is
 * only reachable via OAuth2ClientImpl callbacks (asyncGetAccessToken/asyncRefreshAccessToken
 * failures). Since the client is mocked in filter tests, this function must be called directly
 * after decodeHeaders has set request_headers_.
 *
 * Expected behavior: shouldAllowFailed returns true, continueWithFailedOAuth is called,
 * filter returns Continue.
 */
TEST_F(OAuth2Test, HandleOAuthFailureOnAllowedPath) {
  init(getConfig());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/allowfailed/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  // Use a valid OAuth flow to set request_headers_ without triggering allow-failed behavior.
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));
  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // Now call handleOAuthFailure directly (the path exercised by real OAuth client callbacks).
  // Path matches allow_failed_matcher → should continue as unauthenticated.
  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_->handleOAuthFailure("Token exchange failed"));

  EXPECT_EQ(request_headers.get(OAuth2Headers::get().OAuthStatus)[0]->value().getStringView(),
            "failed");
  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_allow_failed_passthrough").value(), 1);
}

/**
 * Scenario: handleOAuthFailure is called on a regular path (not matching allow_failed_matcher),
 * with extra_details provided.
 *
 * This tests the else branch of OAuth2Filter::handleOAuthFailure (lines 1472-1477) and the
 * non-empty extra_details branch in the details formatting (line 1474).
 *
 * Expected behavior: shouldAllowFailed returns false, sendUnauthorizedResponse is called with
 * "reason: extra_details" formatting, filter returns StopIteration.
 */
TEST_F(OAuth2Test, HandleOAuthFailureOnNonAllowedPathWithExtraDetails) {
  init(getConfig());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/regular/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));
  std::string legit_token{"legit_token"};
  EXPECT_CALL(*validator_, token()).WillRepeatedly(ReturnRef(legit_token));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  // Path does not match allow_failed_matcher → should send 401 and stop.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->handleOAuthFailure("Token exchange failed", "response code: 500"));
}

/**
 * Scenario: shouldAllowFailed is called for the OAuth callback path (/_oauth) when the
 * allow_failed_matcher is configured to match all paths (prefix "/").
 *
 * This tests the redirectPathMatcher guard in shouldAllowFailed (lines 1430-1434): even when
 * allow_failed_matcher matches the callback URL, shouldAllowFailed must return false because
 * the callback path is "hosted" by Envoy and must never reach upstream as unauthenticated.
 *
 * Expected behavior: handleOAuthFailure sends 401 rather than continuing as unauthenticated.
 */
TEST_F(OAuth2Test, AllowFailedBlockedForCallbackPath) {
  // Create a config where allow_failed_matcher matches all paths including /_oauth.
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_forward_bearer_token(true);
  p.set_stat_prefix("my_prefix");
  p.add_auth_scopes("user");
  auto* pass_through = p.add_pass_through_matcher();
  pass_through->set_name(":method");
  pass_through->mutable_string_match()->set_exact("OPTIONS");
  // Configure allow_failed_matcher to match all paths, including the callback path /_oauth.
  auto* allow_failed_matcher = p.add_allow_failed_matcher();
  allow_failed_matcher->set_name(":path");
  allow_failed_matcher->mutable_string_match()->set_prefix("/");
  auto* credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");
  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());
  auto secret_reader = std::make_shared<MockSecretReader>();
  init(makeFilterConfig(p, secret_reader).value());

  // Make a callback request — asyncGetAccessToken is called and returns Idle (async pending).
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));
  // getState returns Idle → decodeHeaders waits for async response.
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_->decodeHeaders(request_headers, false));

  // Now simulate the real OAuth client calling back with a failure.
  // Even though allow_failed_matcher matches "/", shouldAllowFailed returns false for /_oauth
  // because redirectPathMatcher matches it first.
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->handleOAuthFailure("Token exchange failed"));

  EXPECT_EQ(scope_.counterFromString("test.my_prefix.oauth_allow_failed_passthrough").value(), 0);
}

/**
 * Scenario: asyncRefreshAccessToken fails synchronously (FailureStop), meaning the token
 * endpoint cluster was not found and shouldAllowFailed is false — a 401 was already sent
 * synchronously inside asyncRefreshAccessToken.
 *
 * Expected behavior: decodeHeaders returns StopIteration.
 */
TEST_F(OAuth2Test, AllowFailedWithRefreshTokenSyncFailureStop) {
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */));

  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/regular/api"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "OauthExpires=123"},
      {Http::Headers::get().Cookie.get(), "BearerToken=" + TEST_ENCRYPTED_ACCESS_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "OauthHMAC="
       "ZTRlMzU5N2Q4ZDIwZWE5ZTU5NTg3YTU3YTcxZTU0NDFkMzY1ZTc1NjMyODYyMj"
       "RlNjMxZTJmNTZkYzRmZTM0ZQ===="},
      {Http::Headers::get().Cookie.get(), "RefreshToken=" + TEST_ENCRYPTED_REFRESH_TOKEN},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillOnce(Return(true));
  std::string legit_refresh_token{"legit_refresh_token"};
  EXPECT_CALL(*validator_, refreshToken()).WillRepeatedly(ReturnRef(legit_refresh_token));

  EXPECT_CALL(*oauth_client_,
              asyncRefreshAccessToken("legit_refresh_token", TEST_CLIENT_ID,
                                      "asdf_client_secret_fdsa", AuthType::UrlEncodedBody));
  // Sync failure: a 401 or redirect was already sent inside asyncRefreshAccessToken.
  EXPECT_CALL(*oauth_client_, getState()).WillOnce(Return(OAuth2Client::OAuthState::FailureStop));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: asyncGetAccessToken fails synchronously with FailureContinue on the OAuth callback
 * path — meaning the allow-failed path was triggered synchronously inside asyncGetAccessToken.
 *
 * Expected behavior: decodeHeaders returns Continue.
 */
TEST_F(OAuth2Test, OAuthCallbackGetAccessTokenSyncContinue) {
  init(getConfig(false /* forward_bearer_token */, true /* use_refresh_token */));

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/_oauth?code=123&state=" + TEST_ENCODED_STATE},
      {Http::Headers::get().Cookie.get(), "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN},
      {Http::Headers::get().Cookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*oauth_client_, asyncGetAccessToken("123", TEST_CLIENT_ID, "asdf_client_secret_fdsa",
                                                  "https://traffic.example.com" + TEST_CALLBACK,
                                                  TEST_CODE_VERIFIER, AuthType::UrlEncodedBody));
  // Sync success on the allow-failed path: continueDecoding() was called inside
  // asyncGetAccessToken.
  EXPECT_CALL(*oauth_client_, getState())
      .WillOnce(Return(OAuth2Client::OAuthState::FailureContinue));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
}

/**
 * Scenario: decryptToken is called with an empty string.
 * Expected behavior: returns empty string.
 */
TEST_F(OAuth2Test, DecryptTokenEmpty) { EXPECT_EQ(decryptTokenForTest(""), ""); }

/**
 * Scenario: decryptToken is called with a ciphertext that was encrypted with the same HMAC secret.
 * Expected behavior: returns the original plaintext.
 */
TEST_F(OAuth2Test, DecryptTokenSameSecret) {
  const std::string plaintext = "some_access_token_value";
  const std::string ciphertext = encryptTokenForTest(plaintext);
  EXPECT_EQ(decryptTokenForTest(ciphertext), plaintext);
}

/**
 * Scenario: decryptToken is called with a token that is not a valid AES ciphertext (e.g. a
 * legacy unencrypted token or a ciphertext from a different key where PKCS#7 padding fails).
 * Expected behavior: returns the original input unchanged and emits an error log.
 */
TEST_F(OAuth2Test, DecryptTokenDecryptionFails) {
  // This looks like a bearer token but is not valid AES-CBC ciphertext encrypted under the
  // filter's HMAC secret. EVP_DecryptFinal_ex will reject the PKCS#7 padding.
  const std::string unencrypted = "j5Vhtnz_uyhDVTrSri3GzLoroprQYVoXsp61kIq_JC4";
  EXPECT_LOG_CONTAINS("error", "failed to decrypt token",
                      { EXPECT_EQ(decryptTokenForTest(unencrypted), unencrypted); });
}

/**
 * Scenario: decryptToken is called with a ciphertext that, when AES-CBC decrypted under the
 * filter's HMAC secret, passes the PKCS#7 padding check but produces bytes that are not valid
 * HTTP header field values (e.g. null bytes, control characters).
 *
 * This is the "spurious success" path: PKCS#7 padding validation passes with ~1/256 probability
 * when decrypting ciphertext under the wrong key, but the resulting "plaintext" is binary garbage.
 * The same path is reachable by explicitly encrypting a binary string with the correct key.
 *
 * Before the fix: decryptToken returns the garbage plaintext, which later crashes Envoy with
 * HeaderStringValidator::assertValid() when the value is used in a Cookie header.
 * After the fix: decryptToken detects the invalid plaintext and returns the original ciphertext.
 */
TEST_F(OAuth2Test, DecryptTokenSpuriousSuccessReturnsOriginalInput) {
  // Encrypt a string containing bytes that are not valid HTTP header field values
  // (null byte, control chars, high bytes). This ciphertext decrypts correctly under the filter's
  // key, so EVP_DecryptFinal_ex succeeds, but the resulting plaintext fails headerValueIsValid.
  const std::string binary_plaintext("\x00\x01\x02\xff", 4);
  const std::string ciphertext = encryptTokenForTest(binary_plaintext);
  // Tighter assertion: match on the message that is unique to the new headerValueIsValid branch
  // ("plaintext is not a valid header value"), rather than the generic "failed to decrypt token"
  // prefix that is shared with the pre-existing EVP_DecryptFinal_ex failure path. A regression
  // that re-introduced the crash via the old error path would emit a different message and fail
  // this test.
  EXPECT_LOG_CONTAINS("error", "plaintext is not a valid header value",
                      { EXPECT_EQ(decryptTokenForTest(ciphertext), ciphertext); });
}

/**
 * Scenario: A request arrives with a RefreshToken cookie whose AES-CBC decryption "succeeds"
 * (PKCS#7 padding is valid) but produces binary garbage that is not a valid HTTP header value.
 * This can happen when the HMAC secret has been rotated and the old ciphertext accidentally passes
 * the padding check under the new key (~1/256 probability per token per request).
 *
 * Before the fix: decryptAndUpdateOAuthTokenCookies crashes with HeaderStringValidator::assertValid
 * because the binary plaintext is StrJoin-ed into the Cookie header value.
 * After the fix: decodeHeaders continues gracefully and returns a redirect to the OAuth server.
 */
TEST_F(OAuth2Test, GarbagePlaintextCookieDoesNotCrash) {
  // Create a ciphertext that decrypts (under the filter's key) to binary bytes that are not valid
  // HTTP header field values, simulating the spurious-success case.
  const std::string binary_plaintext("\x00\x01\x02\xff", 4);
  const std::string garbage_ciphertext = encryptTokenForTest(binary_plaintext);

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Cookie.get(), "RefreshToken=" + garbage_ciphertext},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));

  // Assert the redirect actually happened: filter took the redirect path (302 with Location)
  // rather than crashing or returning a 401. We only check Status=="302" and Location is set
  // to avoid brittleness from Set-Cookie values, nonce, and CSRF in the full header map.
  // redirectToOAuthServer calls decoder_callbacks_->encodeHeaders with end_stream=true.
  EXPECT_CALL(decoder_callbacks_,
              encodeHeaders_(testing::Truly([](const Http::ResponseHeaderMap& headers) {
                               return headers.getStatusValue() == "302" &&
                                      !headers.getLocationValue().empty();
                             }),
                             true));

  // Tighter assertion: match on the message that is unique to the new headerValueIsValid branch.
  // A regression that re-introduced the crash via the old EVP_DecryptFinal_ex-failure path would
  // emit a different message and cause this test to fail.
  // Before the fix this line would trigger a crash (ENVOY_BUG assertion in HeaderStringValidator).
  // After the fix it should complete without crashing and redirect to the OAuth server.
  EXPECT_LOG_CONTAINS("error", "plaintext is not a valid header value", {
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
              filter_->decodeHeaders(request_headers, false));
  });

  // After the fix, the Cookie header should contain the original (valid ASCII) ciphertext,
  // not the binary garbage that decryption produced.
  auto cookies = Http::Utility::parseCookies(request_headers);
  // Use ASSERT_TRUE first so the test fails clearly (not with out_of_range) if the cookie were
  // dropped instead of preserved.
  ASSERT_TRUE(cookies.contains("RefreshToken"));
  EXPECT_EQ(cookies.at("RefreshToken"), garbage_ciphertext);
}

// Legacy AES-256-CBC ciphertext for the plaintext "access_code". Used by the rolling-upgrade tests
// below to exercise the CBC fallback path with a stable, known-CBC fixture (the production
// encrypt() may produce either GCM or CBC depending on the runtime flag, so we can't rely on
// encryptTokenForTest() to generate a CBC ciphertext deterministically).
static const std::string TEST_LEGACY_CBC_ENCRYPTED_ACCESS_TOKEN =
    "Fc1bBwAAAAAVzVsHAAAAAHDCo6XWwdgw5IYsxjfymIQ";
static const std::string TEST_LEGACY_CBC_PLAINTEXT = "access_code";

// AES-256-GCM ciphertext for the plaintext "access_code" with a 12-byte zero IV. The IV is fixed to
// keep this fixture stable; the production encrypt() uses a random IV. Used as a known-GCM fixture
// so the positive GCM path can be exercised without depending on the runtime flag dispatch in
// encryptTokenForTest().
static const std::string TEST_KNOWN_GCM_ENCRYPTED_ACCESS_TOKEN =
    "gcm.AAAAAAAAAAAAAAAAXKvqQaYSMR-WpXHLNyAmsF4A95dUO3Xxogek";

/**
 * Test fixture parameterized on whether envoy.reloadable_features.oauth2_use_gcm_encryption is
 * enabled. Each TEST_P below runs twice: once with the flag at the default (false, ``encrypt()``
 * emits AES-256-CBC) and once with the flag turned on (true, ``encrypt()`` emits AES-256-GCM
 * with the ``gcm.`` marker). The behaviors asserted here must hold in both cipher modes.
 */
class OAuth2CipherModeTest : public OAuth2Test, public ::testing::WithParamInterface<bool> {
public:
  void SetUp() override {
    if (useGcm()) {
      scoped_runtime_.mergeValues(
          {{"envoy.reloadable_features.oauth2_use_gcm_encryption", "true"}});
    }
  }
  bool useGcm() const { return GetParam(); }

private:
  TestScopedRuntime scoped_runtime_;
};

INSTANTIATE_TEST_SUITE_P(BothCiphers, OAuth2CipherModeTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "GcmEncryption" : "CbcEncryption";
                         });

/**
 * In both cipher modes, a legacy AES-256-CBC ciphertext must be accepted via the CBC fallback,
 * since envoy.reloadable_features.oauth2_legacy_cbc_decrypt_compat defaults to true during the
 * migration window. Turning on GCM encryption must not break decryption of cookies issued by
 * older instances that are still emitting CBC.
 */
TEST_P(OAuth2CipherModeTest, LegacyCbcCookieIsAccepted) {
  primeActiveConfigForTest();
  EXPECT_EQ(0, config_->stats().oauth_legacy_cbc_decrypt_.value());
  EXPECT_EQ(decryptTokenForTest(TEST_LEGACY_CBC_ENCRYPTED_ACCESS_TOKEN), TEST_LEGACY_CBC_PLAINTEXT);
  // Successful CBC fallback must tick oauth_legacy_cbc_decrypt so operators can observe
  // legacy cookie traffic and know when it's safe to flip oauth2_legacy_cbc_decrypt_compat off.
  EXPECT_EQ(1, config_->stats().oauth_legacy_cbc_decrypt_.value());
}

/**
 * In both cipher modes, a valid "gcm."-prefixed ciphertext must decrypt to its original
 * plaintext via the unconditional GCM path, and the CBC fallback log must NOT fire.
 * This guards the post-CVE-2026-47775 happy path against
 * any future flag-coupled regression in decrypt().
 */
TEST_P(OAuth2CipherModeTest, KnownGcmCookieIsAccepted) {
  primeActiveConfigForTest();
  EXPECT_EQ(decryptTokenForTest(TEST_KNOWN_GCM_ENCRYPTED_ACCESS_TOKEN), TEST_LEGACY_CBC_PLAINTEXT);
  // GCM path must never increment the legacy CBC counter.
  EXPECT_EQ(0, config_->stats().oauth_legacy_cbc_decrypt_.value());
}

/**
 * In both cipher modes, encrypt()'s output must round-trip back through decrypt() to the
 * original plaintext, and the wire format must match the mode: no marker when use_gcm=false
 * (legacy CBC), "gcm." marker when use_gcm=true. The CBC fallback log must not fire on the
 * GCM round trip.
 */
TEST_P(OAuth2CipherModeTest, EncryptThenDecryptRoundTrips) {
  primeActiveConfigForTest();
  const std::string plaintext = "some_access_token_value";
  const std::string ciphertext = encryptTokenForTest(plaintext);
  EXPECT_EQ(absl::StartsWith(ciphertext, "gcm."), useGcm())
      << "encrypt() wire format does not match oauth2_use_gcm_encryption=" << useGcm();
  if (useGcm()) {
    EXPECT_EQ(decryptTokenForTest(ciphertext), plaintext);
    EXPECT_EQ(0, config_->stats().oauth_legacy_cbc_decrypt_.value());
  } else {
    EXPECT_EQ(decryptTokenForTest(ciphertext), plaintext);
    EXPECT_EQ(1, config_->stats().oauth_legacy_cbc_decrypt_.value());
  }
}

/**
 * In both cipher modes, attacker garbage (not valid GCM nor valid CBC) must fail cleanly:
 * decryptToken returns the original input and no crash. Flipping use_gcm must not open a door
 * for attacker-chosen plaintext on totally invalid input.
 */
TEST_P(OAuth2CipherModeTest, GarbageCiphertextFailsCleanly) {
  primeActiveConfigForTest();
  // Length > 12 + 16 so the GCM-side size check doesn't short-circuit; also > 16 so the CBC-side
  // size check doesn't either. Neither GCM tag nor CBC padding will validate, so both paths must
  // reject.
  const std::string garbage = "j5Vhtnz_uyhDVTrSri3GzLoroprQYVoXsp61kIq_JC4-extra-bytes";
  EXPECT_LOG_CONTAINS("error", "failed to decrypt token",
                      { EXPECT_EQ(decryptTokenForTest(garbage), garbage); });
}

/**
 * In both cipher modes, a "gcm."-prefixed ciphertext whose decoded payload is too short to
 * hold IV (12) + tag (16) must fail at the size check inside decrypt() before reaching
 * EVP_DecryptFinal_ex. decryptToken returns the original input and logs an error. The cipher
 * mode parameter is irrelevant for this path (decrypt() dispatches on the marker, not the
 * flag) but we run under both to guard against future flag-coupled bugs.
 */
TEST_P(OAuth2CipherModeTest, GcmPrefixedGarbageBelowSizeBoundFailsCleanly) {
  primeActiveConfigForTest();
  // 28-char base64url body decodes to 21 bytes, which is <= the 12 + 16 = 28 minimum the size
  // check enforces. Must be rejected without touching the EVP code path.
  const std::string garbage = "gcm.AAAAAAAAAAAAAAAAAAAAAAAAAAAA";
  EXPECT_LOG_CONTAINS("error", "failed to decrypt token",
                      { EXPECT_EQ(decryptTokenForTest(garbage), garbage); });
}

/**
 * In both cipher modes, a "gcm."-prefixed ciphertext that passes the size check but whose
 * auth tag does not match must fail at EVP_DecryptFinal_ex. decryptToken returns the original
 * input and logs an error. This is the critical security path: flipping use_gcm must never let
 * an unauthenticated GCM ciphertext through.
 */
TEST_P(OAuth2CipherModeTest, GcmPrefixedGarbageAboveSizeBoundFailsCleanly) {
  primeActiveConfigForTest();
  // 48-char base64url body decodes to 36 bytes (> 28), so the size check passes and the tag
  // check is what must reject. All-zero bytes will not match the tag.
  const std::string garbage = "gcm.AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
  EXPECT_LOG_CONTAINS("error", "failed to decrypt token",
                      { EXPECT_EQ(decryptTokenForTest(garbage), garbage); });
}

/**
 * Post-migration state (use_gcm=true, compat=false): only GCM-marked cookies decrypt; legacy
 * CBC cookies are rejected. This is the configuration operators land on after their cookie TTL
 * has elapsed and is what fully closes CVE-2026-47775. Not parameterized — this scenario is
 * specific to the compat-off side of the matrix.
 */
TEST_F(OAuth2Test, PostMigrationConfigRejectsCbcCiphertext) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.oauth2_use_gcm_encryption", "true"},
       {"envoy.reloadable_features.oauth2_legacy_cbc_decrypt_compat", "false"}});
  primeActiveConfigForTest();
  EXPECT_LOG_CONTAINS("error", "failed to decrypt token", {
    EXPECT_EQ(decryptTokenForTest(TEST_LEGACY_CBC_ENCRYPTED_ACCESS_TOKEN),
              TEST_LEGACY_CBC_ENCRYPTED_ACCESS_TOKEN);
  });
  // Rejection path (no marker + compat off) must not tick the legacy CBC counter: nothing was
  // decrypted, just refused.
  EXPECT_EQ(0, config_->stats().oauth_legacy_cbc_decrypt_.value());
}

// The Set-Cookie tail of a bearer token cookie with the default settings and a 600s lifetime.
static const std::string TEST_BEARER_COOKIE_TAIL = ";path=/;Max-Age=600;secure;HttpOnly";

// A token too large for one cookie is written as chunks and a chunk count, each one a cookie the
// browser stores.
TEST_F(OAuth2Test, LargeTokenCookieIsChunked) {
  init(getChunkingConfig(true));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "a.example.com"}};
  const std::string token(9000, 't');

  const auto response = loginForTest(request_headers, token);

  EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "BearerToken_chunks"), "3");
  EXPECT_EQ(absl::StrCat(Http::Utility::parseSetCookieValue(response, "BearerToken_0"),
                         Http::Utility::parseSetCookieValue(response, "BearerToken_1"),
                         Http::Utility::parseSetCookieValue(response, "BearerToken_2")),
            token);
  EXPECT_THAT(setCookies(response), Not(Contains(StartsWith("BearerToken="))));
  for (const std::string& set_cookie : setCookies(response)) {
    EXPECT_LE(set_cookie.size(), DefaultMaxTokenCookieSize);
  }
  EXPECT_EQ(config_->stats().oauth_token_cookie_chunked_.value(), 1);
}

// Without token_cookie_chunking a large token is still written as one cookie.
TEST_F(OAuth2Test, LargeTokenCookieIsNotChunkedWhenDisabled) {
  init(getChunkingConfig(false));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "a.example.com"}};
  const std::string token(9000, 't');

  const auto response = loginForTest(request_headers, token);

  EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "BearerToken"), token);
  EXPECT_THAT(setCookies(response), Not(Contains(StartsWith("BearerToken_"))));
  EXPECT_EQ(config_->stats().oauth_token_cookie_chunked_.value(), 0);
}

// A token cookie of exactly max_cookie_size bytes is written as one cookie, one byte more is
// chunked.
TEST_F(OAuth2Test, TokenCookieChunkingThreshold) {
  const size_t largest_single_token = DefaultMaxTokenCookieSize -
                                      std::string("BearerToken=").size() -
                                      TEST_BEARER_COOKIE_TAIL.size();
  {
    init(getChunkingConfig(true));
    Http::TestRequestHeaderMapImpl request_headers{
        {Http::Headers::get().Host.get(), "a.example.com"}};
    const std::string token(largest_single_token, 't');
    const auto response = loginForTest(request_headers, token);
    EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "BearerToken"), token);
    EXPECT_THAT(setCookies(response),
                Contains(absl::StrCat("BearerToken=", token, TEST_BEARER_COOKIE_TAIL)));
    EXPECT_THAT(setCookies(response), Contains(SizeIs(DefaultMaxTokenCookieSize)));
  }
  {
    init(getChunkingConfig(true));
    Http::TestRequestHeaderMapImpl request_headers{
        {Http::Headers::get().Host.get(), "a.example.com"}};
    const auto response = loginForTest(request_headers, std::string(largest_single_token + 1, 't'));
    EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "BearerToken_chunks"), "2");
  }
}

// A token that does not fit in max_chunks chunks is refused before any cookie is written.
TEST_F(OAuth2Test, OversizedTokenIsRefused) {
  struct TestCase {
    std::string bearer_token_path;
    size_t token_size;
  };
  const std::vector<TestCase> test_cases{
      // More data than all chunks hold.
      {"", DefaultMaxTokenCookieChunks * DefaultMaxTokenCookieSize},
      // A cookie path so long that a chunk has no room for data.
      {absl::StrCat("/", std::string(DefaultMaxTokenCookieSize, 'p')), 10},
  };
  for (const auto& test_case : test_cases) {
    init(getChunkingConfig(true, true, test_case.bearer_token_path));
    Http::TestRequestHeaderMapImpl request_headers{
        {Http::Headers::get().Host.get(), "a.example.com"}};
    startTokenFlowForTest(request_headers);

    // The local reply is the only response, and it sets no cookies.
    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, false))
        .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
          EXPECT_EQ(headers.getStatusValue(), "503");
          EXPECT_THAT(setCookies(headers), testing::IsEmpty());
        });
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Http::Code::ServiceUnavailable, "Service Unavailable", _, _,
                               "OAuth token exceeds the cookie chunk limit"));
    filter_->onGetAccessTokenSuccess(std::string(test_case.token_size, 't'), "", "",
                                     std::chrono::seconds(600));
  }
  EXPECT_EQ(config_->stats().oauth_token_cookie_oversized_.value(), 2);
}

// max_cookie_size and max_chunks bound the chunks Envoy writes.
TEST_F(OAuth2Test, TokenCookieChunkingHonorsConfiguredLimits) {
  constexpr uint32_t max_cookie_size = 1024;
  constexpr uint32_t max_chunks = 3;
  // "BearerToken_<index>=" plus the default cookie tail.
  const size_t chunk_capacity =
      max_cookie_size - std::string("BearerToken_0=").size() - 1 - TEST_BEARER_COOKIE_TAIL.size();
  {
    init(getChunkingConfig(true, true, "", false, "", max_cookie_size, max_chunks));
    Http::TestRequestHeaderMapImpl request_headers{
        {Http::Headers::get().Host.get(), "a.example.com"}};
    const auto response =
        loginForTest(request_headers, std::string(max_chunks * chunk_capacity, 't'));
    EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "BearerToken_chunks"), "3");
    for (const std::string& set_cookie : setCookies(response)) {
      EXPECT_LE(set_cookie.size(), max_cookie_size);
    }
  }
  {
    init(getChunkingConfig(true, true, "", false, "", max_cookie_size, max_chunks));
    Http::TestRequestHeaderMapImpl request_headers{
        {Http::Headers::get().Host.get(), "a.example.com"}};
    startTokenFlowForTest(request_headers);
    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, false));
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Http::Code::ServiceUnavailable, "Service Unavailable", _, _,
                               "OAuth token exceeds the cookie chunk limit"));
    filter_->onGetAccessTokenSuccess(std::string(max_chunks * chunk_capacity + 1, 't'), "", "",
                                     std::chrono::seconds(600));
  }
}

// A refresh that returns an oversized token is refused rather than forwarded upstream.
TEST_F(OAuth2Test, OversizedTokenIsRefusedOnRefresh) {
  init(getChunkingConfig(true));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "a.example.com"},
      {Http::Headers::get().Cookie.get(), "RefreshToken=refresh"}};
  startTokenFlowForTest(request_headers);
  filter_->updateTokens(std::string(DefaultMaxTokenCookieChunks * DefaultMaxTokenCookieSize, 't'),
                        "", "", std::chrono::seconds(600));

  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::ServiceUnavailable, "Service Unavailable", _, _,
                             "OAuth token exceeds the cookie chunk limit"));
  filter_->finishRefreshAccessTokenFlow();
  EXPECT_EQ(config_->stats().oauth_token_cookie_oversized_.value(), 1);
}

// Chunks are rejoined and decrypted before the cookies are validated and forwarded, also when
// token_cookie_chunking is not set, so removing it keeps existing sessions.
TEST_F(OAuth2Test, ChunkedTokenCookieIsRejoinedAndDecrypted) {
  init(getChunkingConfig(false, false));
  const std::string token(6000, 't');
  const std::string encrypted = encryptTokenForTest(token);
  const size_t half = encrypted.size() / 2;
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "a.example.com"},
      {Http::Headers::get().Path.get(), "/resource"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), "BearerToken_1=" + encrypted.substr(half)},
      {Http::Headers::get().Cookie.get(), "BearerToken_0=" + encrypted.substr(0, half)},
      {Http::Headers::get().Cookie.get(), "BearerToken_chunks=2"},
      {Http::Headers::get().Cookie.get(), "Other=1"},
  };
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

  EXPECT_THAT(Http::Utility::parseCookies(request_headers),
              UnorderedElementsAre(Pair("BearerToken", token), Pair("Other", "1")));
  EXPECT_EQ(config_->stats().oauth_token_cookie_reassembled_.value(), 1);
}

// A malformed chunk set is dropped and the single cookie, if any, is used instead.
TEST_F(OAuth2Test, MalformedChunkedTokenCookieFallsBackToSingleCookie) {
  const std::vector<std::vector<std::string>> malformed_chunk_sets{
      // A count below 2 is never written.
      {"BearerToken_chunks=1", "BearerToken_0=chunk"},
      // A count above the API limit is never written.
      {"BearerToken_chunks=17", "BearerToken_0=chunk"},
      {"BearerToken_chunks=two", "BearerToken_0=chunk"},
      // A counted chunk is missing.
      {"BearerToken_chunks=2", "BearerToken_0=chunk"},
      // The chunks are empty.
      {"BearerToken_chunks=2", "BearerToken_0=", "BearerToken_1="},
  };
  for (const auto& chunk_set : malformed_chunk_sets) {
    init(getChunkingConfig(false));
    Http::TestRequestHeaderMapImpl request_headers{
        {Http::Headers::get().Host.get(), "a.example.com"},
        {Http::Headers::get().Path.get(), "/resource"},
        {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
        {Http::Headers::get().Cookie.get(), "BearerToken=single"},
    };
    for (const std::string& cookie : chunk_set) {
      request_headers.addCopy(Http::Headers::get().Cookie, cookie);
    }
    EXPECT_CALL(*validator_, setParams(_, _));
    EXPECT_CALL(*validator_, isValid()).WillOnce(Return(true));

    EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));

    EXPECT_THAT(Http::Utility::parseCookies(request_headers),
                UnorderedElementsAre(Pair("BearerToken", "single")));
  }
  EXPECT_EQ(config_->stats().oauth_token_cookie_malformed_chunks_.value(),
            malformed_chunk_sets.size());
  EXPECT_EQ(config_->stats().oauth_token_cookie_reassembled_.value(), 0);
}

// Sign out deletes every chunk a token cookie may have, with the domain and Secure attributes the
// browser needs to accept the deletion.
TEST_F(OAuth2Test, SignOutDeletesChunkedTokenCookies) {
  init(getChunkingConfig(false, true, "", true, "__Secure-BearerToken"));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "a.example.com"},
      {Http::Headers::get().Path.get(), "/_signout"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
      {Http::Headers::get().Cookie.get(), "__Secure-BearerToken_0=a"},
      {Http::Headers::get().Cookie.get(), "__Secure-BearerToken_1=b"},
      {Http::Headers::get().Cookie.get(), "__Secure-BearerToken_chunks=2"},
      // A malformed count leaves every chunk index to delete.
      {Http::Headers::get().Cookie.get(), "IdToken_chunks=malformed"},
  };
  std::vector<std::string> set_cookies;
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
      .WillOnce([&set_cookies](Http::ResponseHeaderMap& headers, bool) {
        set_cookies = setCookies(headers);
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers, false));

  const std::string deleted =
      "=deleted; path=/; expires=Thu, 01 Jan 1970 00:00:00 GMT;domain=example.com";
  for (const std::string name : {"__Secure-BearerToken", "__Secure-BearerToken_0",
                                 "__Secure-BearerToken_1", "__Secure-BearerToken_chunks"}) {
    EXPECT_THAT(set_cookies, Contains(absl::StrCat(name, deleted, "; Secure")));
  }
  EXPECT_THAT(set_cookies, Not(Contains(StartsWith("__Secure-BearerToken_2="))));
  for (size_t index = 0; index < MaxTokenCookieChunks; ++index) {
    EXPECT_THAT(set_cookies, Contains(absl::StrCat("IdToken_", index, deleted)));
  }
  EXPECT_THAT(set_cookies, Contains(absl::StrCat("IdToken_chunks", deleted)));
  EXPECT_THAT(set_cookies,
              Not(Contains(StartsWith(absl::StrCat("IdToken_", MaxTokenCookieChunks)))));
}

// On refresh, each token cookie replaces the form the client has: stale chunks and a single
// cookie superseded by chunks are deleted, and a rejoined refresh token is kept as one cookie.
TEST_F(OAuth2Test, RefreshReplacesTokenCookieForms) {
  init(getChunkingConfig(true));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "a.example.com"},
      {Http::Headers::get().Cookie.get(), "BearerToken_0=a"},
      {Http::Headers::get().Cookie.get(), "BearerToken_1=b"},
      {Http::Headers::get().Cookie.get(), "BearerToken_2=c"},
      {Http::Headers::get().Cookie.get(), "BearerToken_chunks=3"},
      {Http::Headers::get().Cookie.get(), "IdToken=id"},
      {Http::Headers::get().Cookie.get(), "RefreshToken_0=refresh"},
      {Http::Headers::get().Cookie.get(), "RefreshToken_1=-token"},
      {Http::Headers::get().Cookie.get(), "RefreshToken_chunks=2"},
  };
  startTokenFlowForTest(request_headers);
  // The provider returns no new refresh token, so the client's one is kept.
  filter_->updateTokens(std::string(5000, 'a'), std::string(5000, 'i'), "",
                        std::chrono::seconds(600));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  filter_->finishRefreshAccessTokenFlow();

  Http::TestResponseHeaderMapImpl response;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(response, false));

  EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "BearerToken_chunks"), "2");
  EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "BearerToken_2"), "deleted");
  EXPECT_THAT(setCookies(response), Not(Contains(StartsWith("BearerToken="))));
  EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "IdToken_chunks"), "2");
  EXPECT_EQ(Http::Utility::parseSetCookieValue(response, "IdToken"), "deleted");
  EXPECT_THAT(setCookies(response), Contains(StartsWith("RefreshToken=refresh-token;")));
  for (const std::string name : {"RefreshToken_0", "RefreshToken_1", "RefreshToken_chunks"}) {
    EXPECT_EQ(Http::Utility::parseSetCookieValue(response, name), "deleted");
  }
}

// A token the provider no longer returns has every form of its cookie deleted.
TEST_F(OAuth2Test, MissingTokenDeletesItsChunkedCookies) {
  init(getChunkingConfig(true));
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "a.example.com"},
      {Http::Headers::get().Cookie.get(), "IdToken=id"},
      {Http::Headers::get().Cookie.get(), "IdToken_0=a"},
      {Http::Headers::get().Cookie.get(), "IdToken_1=b"},
      {Http::Headers::get().Cookie.get(), "IdToken_chunks=2"},
  };

  const auto response = loginForTest(request_headers, "access", /*id_token=*/"");

  for (const std::string name : {"IdToken", "IdToken_0", "IdToken_1", "IdToken_chunks"}) {
    EXPECT_EQ(Http::Utility::parseSetCookieValue(response, name), "deleted");
  }
}

// Chunked cookies written at login pass HMAC validation when the browser sends them back.
TEST_F(OAuth2Test, ChunkedTokenCookiesRoundTripThroughValidator) {
  test_time_.setSystemTime(SystemTime(std::chrono::seconds(1000)));
  const FilterConfigSharedPtr config = getChunkingConfig(true, false);
  const std::string access_token(6000, 'a');
  initWithRealValidator(config);
  Http::TestRequestHeaderMapImpl login_headers{{Http::Headers::get().Host.get(), "a.example.com"}};
  const auto login_response = loginForTest(login_headers, access_token, std::string(6000, 'i'));
  EXPECT_EQ(config->stats().oauth_token_cookie_chunked_.value(), 2);

  initWithRealValidator(config);
  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Host.get(), "a.example.com"},
      {Http::Headers::get().Path.get(), "/resource"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Cookie.get(), cookieHeaderFromSetCookies(login_response)},
  };

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, false));
  EXPECT_EQ(Http::Utility::parseCookieValue(request_headers, "BearerToken"), access_token);
  EXPECT_EQ(config->stats().oauth_token_cookie_reassembled_.value(), 2);
}

TEST_F(OAuth2Test, RedirectWithUsePushesAuthorizationRequestInsteadOfRedirecting) {
  envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
  auto* endpoint = p.mutable_token_endpoint();
  endpoint->set_cluster("auth.example.com");
  endpoint->set_uri("auth.example.com/_oauth");
  endpoint->mutable_timeout()->set_seconds(1);
  p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
  p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
  p.set_authorization_endpoint("https://auth.example.com/oauth/authorize/");
  p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
  p.set_use_par(true);
  auto* par_endpoint = p.mutable_par_endpoint();
  par_endpoint->set_cluster("auth.example.com");
  par_endpoint->set_uri("auth.example.com/_par");
  par_endpoint->mutable_timeout()->set_seconds(1);

  auto credentials = p.mutable_credentials();
  credentials->set_client_id(TEST_CLIENT_ID);
  credentials->mutable_token_secret()->set_name("secret");
  credentials->mutable_hmac_secret()->set_name("hmac");

  MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());
  auto secret_reader = std::make_shared<MockSecretReader>();
  init(makeFilterConfig(p, secret_reader).value());

  Http::TestRequestHeaderMapImpl request_headers{
      {Http::Headers::get().Path.get(), "/original_path"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  OAuth2Client::FormParams sent_params;
  EXPECT_CALL(*oauth_client_, asyncPushAuthorizationRequest(_, TEST_CLIENT_ID, _, _))
      .WillOnce([&sent_params](const OAuth2Client::FormParams& params, const std::string&,
                               const std::string&, AuthType) { sent_params = params; });
  // The browser is not redirected; the redirect happens after the PAR response.
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers, false));

  std::map<std::string, std::string> sent(sent_params.begin(), sent_params.end());
  EXPECT_NE(sent.find("state"), sent.end());
  EXPECT_NE(sent.find("code_challenge"), sent.end());
  EXPECT_EQ("https://traffic.example.com/_oauth", sent.at("redirect_uri"));
  EXPECT_EQ(sent.find("client_id"), sent.end());
}

// Tests for the browser redirect sent once a Pushed Authorization Request (RFC 9126) succeeds.
class OAuth2ParRedirectTest : public OAuth2Test {
public:
  static constexpr absl::string_view kRequestUri =
      "urn:ietf:params:oauth:request_uri:6esc_11ACC5bwc014ltc14eY22c";
  static constexpr absl::string_view kEncodedRequestUri =
      "urn%3Aietf%3Aparams%3Aoauth%3Arequest_uri%3A6esc_11ACC5bwc014ltc14eY22c";

  envoy::extensions::filters::http::oauth2::v3::OAuth2Config parProtoConfig(
      bool use_par = true,
      const std::string& authorization_endpoint = "https://auth.example.com/oauth/authorize/",
      const std::string& client_id = TEST_CLIENT_ID) {
    envoy::extensions::filters::http::oauth2::v3::OAuth2Config p;
    auto* endpoint = p.mutable_token_endpoint();
    endpoint->set_cluster("auth.example.com");
    endpoint->set_uri("auth.example.com/_oauth");
    endpoint->mutable_timeout()->set_seconds(1);
    p.set_redirect_uri("%REQ(:scheme)%://%REQ(:authority)%" + TEST_CALLBACK);
    p.mutable_redirect_path_matcher()->mutable_path()->set_exact(TEST_CALLBACK);
    p.set_authorization_endpoint(authorization_endpoint);
    p.mutable_signout_path()->mutable_path()->set_exact("/_signout");
    p.add_auth_scopes("user");
    p.add_auth_scopes("openid");
    p.set_use_par(use_par);
    auto* par_endpoint = p.mutable_par_endpoint();
    par_endpoint->set_cluster("auth.example.com");
    par_endpoint->set_uri("auth.example.com/_par");
    par_endpoint->mutable_timeout()->set_seconds(1);
    auto* credentials = p.mutable_credentials();
    credentials->set_client_id(client_id);
    credentials->mutable_token_secret()->set_name("secret");
    credentials->mutable_hmac_secret()->set_name("hmac");
    return p;
  }

  void initPar(const envoy::extensions::filters::http::oauth2::v3::OAuth2Config& p) {
    MessageUtil::validate(p, ProtobufMessage::getStrictValidationVisitor());
    init(makeFilterConfig(p, std::make_shared<MockSecretReader>()).value());
  }

  // Sends an unauthenticated request so that the filter pushes the authorization request, and
  // returns the parameters that were pushed. The browser must not be answered at this point.
  OAuth2Client::FormParams startParFlow() {
    EXPECT_CALL(*validator_, setParams(_, _));
    EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
    EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillRepeatedly(Return(false));
    OAuth2Client::FormParams pushed;
    EXPECT_CALL(*oauth_client_, asyncPushAuthorizationRequest(_, _, _, _))
        .WillOnce(testing::SaveArg<0>(&pushed));
    EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
              filter_->decodeHeaders(request_headers_, false));
    return pushed;
  }

  // Runs the PAR flow with `request_uri` returned by the PAR endpoint and returns the Location
  // of the single redirect that is sent.
  std::string redirectLocationFor(const std::string& request_uri) {
    startParFlow();
    std::string location;
    EXPECT_CALL(*oauth_client_, pushedRequestUri()).WillRepeatedly(ReturnRef(request_uri));
    EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
        .WillOnce([&location](Http::ResponseHeaderMap& headers, bool) {
          EXPECT_EQ("302", headers.getStatusValue());
          location = std::string(headers.getLocationValue());
        });
    filter_->onPushAuthorizationRequestSuccess();
    return location;
  }

  // The Set-Cookie headers produced by redirectToOAuthServer() with the default cookie settings.
  static std::vector<std::pair<std::string, std::string>> defaultFlowCookies() {
    const std::string tail = ";path=/;Max-Age=600;secure;HttpOnly";
    return {
        {Http::Headers::get().SetCookie.get(),
         "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + tail},
        {Http::Headers::get().SetCookie.get(), "OauthNonce=" + TEST_CSRF_TOKEN + tail},
        {Http::Headers::get().SetCookie.get(),
         "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER + tail},
        {Http::Headers::get().SetCookie.get(),
         "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + tail},
    };
  }

  Http::TestRequestHeaderMapImpl request_headers_{
      {Http::Headers::get().Path.get(), "/original_path?var1=1&var2=2"},
      {Http::Headers::get().Host.get(), "traffic.example.com"},
      {Http::Headers::get().Method.get(), Http::Headers::get().MethodValues.Get},
      {Http::Headers::get().Scheme.get(), "https"},
  };
};

// A successful PAR sends exactly one 302 to the authorization endpoint with only client_id and the
// encoded request_uri, carrying the CSRF nonce and PKCE code verifier cookies unchanged.
TEST_F(OAuth2ParRedirectTest, SuccessRedirectsWithClientIdAndRequestUri) {
  initPar(parProtoConfig());

  // No response may be sent while the PAR request is in flight.
  bool par_completed = false;
  Http::TestResponseHeaderMapImpl expected_headers{{Http::Headers::get().Status.get(), "302"}};
  for (const auto& [key, value] : defaultFlowCookies()) {
    expected_headers.addCopy(key, value);
  }
  expected_headers.addCopy(Http::Headers::get().Location.get(),
                           absl::StrCat("https://auth.example.com/oauth/authorize/?client_id=",
                                        TEST_CLIENT_ID, "&request_uri=", kEncodedRequestUri));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true))
      .WillOnce([&par_completed](Http::ResponseHeaderMap&, bool) { EXPECT_TRUE(par_completed); });

  startParFlow();
  EXPECT_EQ(0, config_->stats().oauth_unauthorized_rq_.value());

  const std::string request_uri(kRequestUri);
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).WillRepeatedly(ReturnRef(request_uri));
  par_completed = true;
  filter_->onPushAuthorizationRequestSuccess();

  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(0, config_->stats().oauth_failure_.value());
}

// The authorization parameters, including query parameters configured on the authorization
// endpoint, are pushed to the PAR endpoint and never appear in the browser redirect.
TEST_F(OAuth2ParRedirectTest, RedirectDoesNotExposePushedParameters) {
  initPar(parProtoConfig(true, "https://auth.example.com/oauth/authorize/?foo=bar"));

  const std::string request_uri(kRequestUri);
  startParFlow();
  std::string location;
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).WillRepeatedly(ReturnRef(request_uri));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
      .WillOnce([&location](Http::ResponseHeaderMap& headers, bool) {
        location = std::string(headers.getLocationValue());
      });
  filter_->onPushAuthorizationRequestSuccess();

  EXPECT_THAT(location, StartsWith("https://auth.example.com/oauth/authorize/?"));
  const auto params = Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(location);
  EXPECT_THAT(params.data(),
              UnorderedElementsAre(Pair("client_id", testing::ElementsAre(TEST_CLIENT_ID)),
                                   Pair("request_uri", testing::ElementsAre(request_uri))));
  for (const absl::string_view name :
       {"scope", "state", "redirect_uri", "code_challenge", "code_challenge_method",
        "response_type", "foo", "client_secret", "client_assertion", "client_assertion_type"}) {
    EXPECT_THAT(location, Not(HasSubstr(absl::StrCat(name, "=")))) << name;
  }
  EXPECT_THAT(location, Not(HasSubstr("asdf_client_secret_fdsa")));
  EXPECT_THAT(location, Not(HasSubstr(TEST_CODE_CHALLENGE)));
}

// The parameters missing from the redirect were pushed to the PAR endpoint instead.
TEST_F(OAuth2ParRedirectTest, OmittedParametersWerePushed) {
  initPar(parProtoConfig(true, "https://auth.example.com/oauth/authorize/?foo=bar"));

  const OAuth2Client::FormParams pushed = startParFlow();
  std::map<std::string, std::string> pushed_map(pushed.begin(), pushed.end());
  EXPECT_EQ("bar", pushed_map["foo"]);
  EXPECT_EQ("code", pushed_map["response_type"]);
  EXPECT_EQ("S256", pushed_map["code_challenge_method"]);
  EXPECT_EQ(TEST_CODE_CHALLENGE, pushed_map["code_challenge"]);
  EXPECT_FALSE(pushed_map["state"].empty());
  EXPECT_FALSE(pushed_map["scope"].empty());
}

// request_uri values with reserved characters are percent-encoded like other Envoy-built query
// values (everything except ALPHA / DIGIT / "*" / "-" / "." / "_"), and decode back unchanged.
// Each case is its own test so the filter is initialized once per test.
void expectEncodedRequestUriRedirect(OAuth2ParRedirectTest& test, const std::string& request_uri,
                                     const std::string& encoded) {
  test.initPar(test.parProtoConfig());
  const std::string location = test.redirectLocationFor(request_uri);
  EXPECT_EQ(absl::StrCat("https://auth.example.com/oauth/authorize/?client_id=", TEST_CLIENT_ID,
                         "&request_uri=", encoded),
            location);
  const auto params = Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(location);
  EXPECT_EQ(request_uri, params.getFirstValue("request_uri").value_or(""));
}

TEST_F(OAuth2ParRedirectTest, RequestUriEncodesUrnColons) {
  expectEncodedRequestUriRedirect(*this, std::string(kRequestUri), std::string(kEncodedRequestUri));
}

TEST_F(OAuth2ParRedirectTest, RequestUriEncodesUrlQueryAndFragment) {
  expectEncodedRequestUriRedirect(
      *this, "https://as.example.com/par/requests?id=a1&x=y#frag",
      "https%3A%2F%2Fas.example.com%2Fpar%2Frequests%3Fid%3Da1%26x%3Dy%23frag");
}

TEST_F(OAuth2ParRedirectTest, RequestUriEncodesPercentSpacePlusAndTilde) {
  expectEncodedRequestUriRedirect(*this, "urn:example:100%25 off+plus=/~",
                                  "urn%3Aexample%3A100%2525%20off%2Bplus%3D%2F%7E");
}

// client_id is percent-encoded as well.
TEST_F(OAuth2ParRedirectTest, ClientIdIsPercentEncoded) {
  initPar(parProtoConfig(true, "https://auth.example.com/oauth/authorize/", "my client:id/1"));
  EXPECT_EQ(absl::StrCat("https://auth.example.com/oauth/authorize/?client_id=my%20client%3Aid%2F1"
                         "&request_uri=",
                         kEncodedRequestUri),
            redirectLocationFor(std::string(kRequestUri)));
}

// Configured cookie attributes (domain, SameSite, Partitioned) on the nonce and code verifier
// cookies are kept in the PAR redirect.
TEST_F(OAuth2ParRedirectTest, RedirectKeepsCookieAttributes) {
  auto p = parProtoConfig();
  p.mutable_credentials()->set_cookie_domain("example.com");
  auto* cookie_configs = p.mutable_cookie_configs();
  cookie_configs->mutable_oauth_nonce_cookie_config()->set_same_site(
      envoy::extensions::filters::http::oauth2::v3::CookieConfig::STRICT);
  auto* code_verifier_config = cookie_configs->mutable_code_verifier_cookie_config();
  code_verifier_config->set_same_site(
      envoy::extensions::filters::http::oauth2::v3::CookieConfig::NONE);
  code_verifier_config->set_partitioned(true);
  initPar(p);

  const std::string nonce_tail = ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly;"
                                 "SameSite=Strict";
  const std::string verifier_tail = ";domain=example.com;path=/;Max-Age=600;secure;HttpOnly;"
                                    "SameSite=None;Partitioned";
  Http::TestResponseHeaderMapImpl expected_headers{
      {Http::Headers::get().Status.get(), "302"},
      {Http::Headers::get().SetCookie.get(),
       "OauthNonce.00000000075bcd15=" + TEST_CSRF_TOKEN + nonce_tail},
      {Http::Headers::get().SetCookie.get(), "OauthNonce=" + TEST_CSRF_TOKEN + nonce_tail},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier.00000000075bcd15=" + TEST_ENCRYPTED_CODE_VERIFIER + verifier_tail},
      {Http::Headers::get().SetCookie.get(),
       "CodeVerifier=" + TEST_ENCRYPTED_CODE_VERIFIER + verifier_tail},
      {Http::Headers::get().Location.get(),
       absl::StrCat("https://auth.example.com/oauth/authorize/?client_id=", TEST_CLIENT_ID,
                    "&request_uri=", kEncodedRequestUri)},
  };
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  startParFlow();
  const std::string request_uri(kRequestUri);
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).WillRepeatedly(ReturnRef(request_uri));
  filter_->onPushAuthorizationRequestSuccess();
}

// The async client may complete inline, before asyncPushAuthorizationRequest() returns. The
// redirect is still sent exactly once and decodeHeaders() still stops iteration.
TEST_F(OAuth2ParRedirectTest, InlineParSuccessSendsOneRedirect) {
  initPar(parProtoConfig());
  const std::string request_uri(kRequestUri);

  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillRepeatedly(Return(false));
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).WillRepeatedly(ReturnRef(request_uri));
  EXPECT_CALL(*oauth_client_, asyncPushAuthorizationRequest(_, _, _, _))
      .WillOnce([this](const OAuth2Client::FormParams&, const std::string&, const std::string&,
                       AuthType) { filter_->onPushAuthorizationRequestSuccess(); });
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true))
      .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ("302", headers.getStatusValue());
        EXPECT_THAT(std::string(headers.getLocationValue()), HasSubstr("request_uri="));
      });

  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
}

// The request is never forwarded upstream: decoding stays stopped during PAR and after the
// redirect is sent.
TEST_F(OAuth2ParRedirectTest, RequestIsNotForwardedUpstream) {
  initPar(parProtoConfig());
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  const std::string request_uri(kRequestUri);
  startParFlow();
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).WillRepeatedly(ReturnRef(request_uri));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true));
  filter_->onPushAuthorizationRequestSuccess();
}

// RFC 8707 resource indicators are sent to the PAR endpoint, not dropped.
TEST_F(OAuth2ParRedirectTest, ResourcesArePushedToParEndpoint) {
  auto p = parProtoConfig();
  p.add_resources("https://api.example.com");
  initPar(p);

  const OAuth2Client::FormParams pushed = startParFlow();
  EXPECT_THAT(pushed, testing::Contains(Pair("resource", "https://api.example.com")));
}

// A second success callback must not send a second response.
TEST_F(OAuth2ParRedirectTest, RepeatedSuccessCallbackSendsOneRedirect) {
  initPar(parProtoConfig());
  startParFlow();
  const std::string request_uri(kRequestUri);
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).WillRepeatedly(ReturnRef(request_uri));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  filter_->onPushAuthorizationRequestSuccess();
  filter_->onPushAuthorizationRequestSuccess();
  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
}

// A success callback with no PAR redirect pending (for example PAR not in use) sends nothing.
TEST_F(OAuth2ParRedirectTest, SuccessCallbackWithoutPendingRedirectIsIgnored) {
  initPar(parProtoConfig(/*use_par=*/false));
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).Times(0);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);

  filter_->onPushAuthorizationRequestSuccess();
  EXPECT_EQ(0, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(0, config_->stats().oauth_failure_.value());
}

// An empty request_uri fails closed with 401 instead of redirecting.
TEST_F(OAuth2ParRedirectTest, EmptyRequestUriFailsClosed) {
  initPar(parProtoConfig());
  startParFlow();
  const std::string empty;
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).WillRepeatedly(ReturnRef(empty));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Unauthorized, _, _, _,
                                                 "PAR response did not provide a request_uri"));
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _))
      .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ("401", headers.getStatusValue());
        EXPECT_EQ("", headers.getLocationValue());
      });

  filter_->onPushAuthorizationRequestSuccess();
  EXPECT_EQ(0, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(1, config_->stats().oauth_failure_.value());
}

// A failed PAR request ends in a 401 and never in an authorization redirect.
TEST_F(OAuth2ParRedirectTest, ParFailureNeverRedirects) {
  initPar(parProtoConfig());
  startParFlow();
  EXPECT_CALL(*oauth_client_, pushedRequestUri()).Times(0);
  // The mock's sendLocalReply() encodes the 401 headers followed by a body.
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _))
      .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ("401", headers.getStatusValue());
        EXPECT_EQ("", headers.getLocationValue());
      });

  filter_->onPushAuthorizationRequestFailure();
  EXPECT_EQ(0, config_->stats().oauth_unauthorized_rq_.value());
  EXPECT_EQ(1, config_->stats().oauth_failure_.value());
}

// Destroying the stream while PAR is in flight cancels the client and sends nothing.
TEST_F(OAuth2ParRedirectTest, StreamDestroyedDuringParCancelsClient) {
  initPar(parProtoConfig());
  startParFlow();
  EXPECT_CALL(*oauth_client_, cancel());
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  filter_->onDestroy();
}

// With use_par false (even with par_endpoint configured) the standard redirect is unchanged.
TEST_F(OAuth2ParRedirectTest, UseParDisabledKeepsStandardRedirect) {
  initPar(parProtoConfig(/*use_par=*/false));
  EXPECT_CALL(*validator_, setParams(_, _));
  EXPECT_CALL(*validator_, isValid()).WillOnce(Return(false));
  EXPECT_CALL(*validator_, canUpdateTokenByRefreshToken()).WillRepeatedly(Return(false));
  EXPECT_CALL(*oauth_client_, asyncPushAuthorizationRequest(_, _, _, _)).Times(0);

  Http::TestResponseHeaderMapImpl expected_headers{{Http::Headers::get().Status.get(), "302"}};
  for (const auto& [key, value] : defaultFlowCookies()) {
    expected_headers.addCopy(key, value);
  }
  expected_headers.addCopy(Http::Headers::get().Location.get(),
                           "https://auth.example.com/oauth/authorize/?client_id=" + TEST_CLIENT_ID +
                               "&code_challenge=" + TEST_CODE_CHALLENGE +
                               "&code_challenge_method=S256"
                               "&redirect_uri=https%3A%2F%2Ftraffic.example.com%2F_oauth"
                               "&response_type=code&scope=user%20openid&state=" +
                               TEST_ENCODED_STATE);
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(HeaderMapEqualRef(&expected_headers), true));

  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(request_headers_, false));
  EXPECT_EQ(1, config_->stats().oauth_unauthorized_rq_.value());
}

} // namespace Oauth2
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
