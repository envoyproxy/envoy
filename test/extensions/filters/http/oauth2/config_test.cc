#include "envoy/extensions/filters/http/oauth2/v3/oauth.pb.h"

#include "source/common/protobuf/message_validator_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/secret/secret_provider_impl.h"
#include "source/extensions/filters/http/oauth2/config.h"

#include "test/mocks/init/mocks.h"
#include "test/mocks/secret/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"

#include "absl/strings/string_view.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Oauth2 {

using ::Envoy::StatusHelpers::HasStatusMessage;
using testing::NiceMock;
using testing::Return;

namespace {

// This loads one of the secrets in credentials, and fails the other one.
void expectInvalidSecretConfig(const std::string& failed_secret_name,
                               const std::string& status_message) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  retry_policy:
    retry_back_off:
      base_interval: 1s
      max_interval: 10s
    num_retries: 5
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_scopes:
  - user
  - openid
  - email
  resources:
  - oauth2-resource
  - http://example.com
  - https://example.com
  auth_type: "BASIC_AUTH"
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager,
          findStaticGenericSecretProvider(failed_secret_name == "token" ? "hmac" : "token"))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_THAT(result, HasStatusMessage(status_message));
}

} // namespace

TEST(ConfigTest, CreateFilter) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  retry_policy:
    retry_back_off:
      base_interval: 1s
      max_interval: 10s
    num_retries: 5
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
    cookie_names:
      bearer_token: BearerToken
      oauth_hmac: OauthHMAC
      oauth_expires: OauthExpires
      id_token: IdToken
      refresh_token: RefreshToken
    cookie_domain: example.com
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_scopes:
  - user
  - openid
  - email
  resources:
  - oauth2-resource
  - http://example.com
  - https://example.com
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  // This returns non-nullptr for token_secret and hmac_secret.
  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  EXPECT_CALL(context, messageValidationVisitor());
  EXPECT_CALL(context.server_factory_context_, clusterManager()).Times(2);
  EXPECT_CALL(context, scope());
  EXPECT_CALL(context.server_factory_context_, timeSource());
  EXPECT_CALL(context, initManager());
  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(*proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callback;
  EXPECT_CALL(filter_callback, addStreamFilter(_));
  cb(filter_callback);
}

TEST(ConfigTest, CreateFilterWithServerContext) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context;
  server_context.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(server_context, secretManager()).WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));
  Server::Configuration::ExtraFactoryContext extra_context{
      server_context.messageValidationVisitor(), "stats"};

  Http::FilterFactoryCb cb =
      factory.createHttpFilterFactoryFromProto(*proto_config, server_context, extra_context)
          .value();
  Http::MockFilterChainFactoryCallbacks filter_callback;
  EXPECT_CALL(filter_callback, addStreamFilter(_));
  cb(filter_callback);
}

TEST(ConfigTest, CreateFilterTlsClientAuthWithoutTokenSecret) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  retry_policy:
    retry_back_off:
      base_interval: 1s
      max_interval: 10s
    num_retries: 5
  credentials:
    client_id: "secret"
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_scopes:
  - user
  - openid
  - email
  resources:
  - oauth2-resource
  - http://example.com
  - https://example.com
  auth_type: "TLS_CLIENT_AUTH"
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  EXPECT_CALL(context, messageValidationVisitor());
  EXPECT_CALL(context.server_factory_context_, clusterManager()).Times(2);
  EXPECT_CALL(context, scope());
  EXPECT_CALL(context.server_factory_context_, timeSource());
  EXPECT_CALL(context, initManager());
  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(*proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callback;
  EXPECT_CALL(filter_callback, addStreamFilter(_));
  cb(filter_callback);
}

TEST(ConfigTest, CreateFilterTlsClientAuthWithTokenSecret) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  retry_policy:
    retry_back_off:
      base_interval: 1s
      max_interval: 10s
    num_retries: 5
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_scopes:
  - user
  - openid
  - email
  resources:
  - oauth2-resource
  - http://example.com
  - https://example.com
  auth_type: "TLS_CLIENT_AUTH"
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  EXPECT_CALL(context, messageValidationVisitor());
  EXPECT_CALL(context.server_factory_context_, clusterManager()).Times(2);
  EXPECT_CALL(context, scope());
  EXPECT_CALL(context.server_factory_context_, timeSource());
  EXPECT_CALL(context, initManager());
  EXPECT_LOG_CONTAINS(
      "debug", "OAuth2 filter: token_secret is ignored when auth_type is TLS_CLIENT_AUTH", {
        Http::FilterFactoryCb cb =
            factory.createFilterFactoryFromProto(*proto_config, "stats", context).value();
        Http::MockFilterChainFactoryCallbacks filter_callback;
        EXPECT_CALL(filter_callback, addStreamFilter(_));
        cb(filter_callback);
      });
}

TEST(ConfigTest, CreateFilterPrivateKeyJwt) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: private_key
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_type: "PRIVATE_KEY_JWT"
  private_key_jwt_config:
    signing_algorithm: RS256
    assertion_lifetime: 120s
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  EXPECT_CALL(context, messageValidationVisitor());
  EXPECT_CALL(context.server_factory_context_, clusterManager()).Times(2);
  EXPECT_CALL(context, scope());
  EXPECT_CALL(context.server_factory_context_, timeSource());
  EXPECT_CALL(context, initManager());
  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(*proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callback;
  EXPECT_CALL(filter_callback, addStreamFilter(_));
  cb(filter_callback);
}

TEST(ConfigTest, PrivateKeyJwtInvalidAssertionLifetime) {
  // A non-positive assertion_lifetime is rejected by the PGV duration rule at config ingestion.
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: private_key
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_type: "PRIVATE_KEY_JWT"
  private_key_jwt_config:
    signing_algorithm: ES256
    assertion_lifetime: 0s
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;

  EXPECT_THROW_WITH_REGEX(
      factory.createFilterFactoryFromProto(*proto_config, "stats", context).status().IgnoreError(),
      EnvoyException, "value must be greater than");
}

TEST(ConfigTest, PrivateKeyJwtMissingTokenSecret) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_type: "PRIVATE_KEY_JWT"
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_THAT(result,
              HasStatusMessage("token_secret is required when auth_type is not TLS_CLIENT_AUTH"));
}

TEST(ConfigTest, PrivateKeyJwtWithAssertionAudience) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: private_key
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_type: "PRIVATE_KEY_JWT"
  private_key_jwt_config:
    signing_algorithm: RS256
    assertion_lifetime: 120s
    assertion_audience: "https://issuer.example.com"
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  EXPECT_CALL(context, messageValidationVisitor());
  EXPECT_CALL(context.server_factory_context_, clusterManager()).Times(2);
  EXPECT_CALL(context, scope());
  EXPECT_CALL(context.server_factory_context_, timeSource());
  EXPECT_CALL(context, initManager());
  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(*proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callback;
  EXPECT_CALL(filter_callback, addStreamFilter(_));
  cb(filter_callback);
}

TEST(ConfigTest, MissingTokenSecretNonTlsClientAuth) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  retry_policy:
    retry_back_off:
      base_interval: 1s
      max_interval: 10s
    num_retries: 5
  credentials:
    client_id: "secret"
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_scopes:
  - user
  - openid
  - email
  resources:
  - oauth2-resource
  - http://example.com
  - https://example.com
  auth_type: "BASIC_AUTH"
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_THAT(result,
              HasStatusMessage("token_secret is required when auth_type is not TLS_CLIENT_AUTH"));
}

TEST(ConfigTest, InvalidTokenSecret) {
  expectInvalidSecretConfig("token", "invalid token secret configuration");
}

TEST(ConfigTest, InvalidHmacSecret) {
  expectInvalidSecretConfig("hmac", "invalid HMAC secret configuration");
}

TEST(ConfigTest, CreateFilterMissingConfig) {
  OAuth2Config config;

  envoy::extensions::filters::http::oauth2::v3::OAuth2 proto_config;

  NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  const auto result =
      config.createFilterFactoryFromProto(proto_config, "whatever", factory_context);
  // Empty config is valid, config can be provided at route level.
  EXPECT_OK(result);
}

TEST(ConfigTest, CreateRouteSpecificConfig) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
    )EOF";

  envoy::extensions::filters::http::oauth2::v3::OAuth2PerRoute route_config;
  TestUtility::loadFromYaml(yaml, route_config);

  OAuth2Config factory;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  context.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context, secretManager()).WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  auto& validation_visitor = ProtobufMessage::getNullValidationVisitor();
  const std::string empty_stats_prefix;
  Server::Configuration::ExtraFactoryContext extra_context{validation_visitor, empty_stats_prefix};
  const auto result =
      factory.createHttpFilterRouteConfigTyped(route_config, context, extra_context);
  EXPECT_OK(result);
}

// The SDS secrets of a route level configuration must be warmed up with the init manager that the
// enclosing route configuration provides, i.e. an init target must be added to it for every secret
// that the route level configuration subscribes to.
TEST(ConfigTest, CreateRouteSpecificConfigWithSdsSecrets) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
      sds_config:
        path_config_source:
          path: "/some/token_secret.yaml"
    hmac_secret:
      name: hmac
      sds_config:
        path_config_source:
          path: "/some/hmac_secret.yaml"
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
    )EOF";

  envoy::extensions::filters::http::oauth2::v3::OAuth2PerRoute route_config;
  TestUtility::loadFromYaml(yaml, route_config);

  OAuth2Config factory;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  context.cluster_manager_.initializeClusters({"foo"}, {});

  // One init target per secret is added to the init manager of the extra context, and none to the
  // init manager of the server, which may already be initialized when a route configuration is
  // created.
  NiceMock<Init::MockManager> init_manager;
  EXPECT_CALL(init_manager, add(_)).Times(2);
  EXPECT_CALL(context.init_manager_, add(_)).Times(0);

  auto& validation_visitor = ProtobufMessage::getNullValidationVisitor();
  const std::string empty_stats_prefix;
  Server::Configuration::ExtraFactoryContext extra_context{validation_visitor, empty_stats_prefix,
                                                           makeOptRef<Init::Manager>(init_manager)};
  const auto result =
      factory.createHttpFilterRouteConfigTyped(route_config, context, extra_context);
  EXPECT_OK(result);
}

TEST(ConfigTest, WrongCookieName) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  retry_policy:
    retry_back_off:
      base_interval: 1s
      max_interval: 10s
    num_retries: 5
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
    cookie_names:
      bearer_token: "?"
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_scopes:
  - user
  - openid
  - email
  resources:
  - oauth2-resource
  - http://example.com
  - https://example.com
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;

  EXPECT_THROW_WITH_REGEX(
      factory.createFilterFactoryFromProto(*proto_config, "stats", context).status().IgnoreError(),
      EnvoyException, "value does not match regex pattern");
}

TEST(ConfigTest, WrongCombinationOfPreserveAuthorizationAndForwardBearer) {
  const std::string yaml = R"EOF(
config:
  forward_bearer_token: true
  preserve_authorization_header: true
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  retry_policy:
    retry_back_off:
      base_interval: 1s
      max_interval: 10s
    num_retries: 5
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
    cookie_names:
      bearer_token: BearerToken
      oauth_hmac: OauthHMAC
      oauth_expires: OauthExpires
      id_token: IdToken
      refresh_token: RefreshToken
    cookie_domain: example.com
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  auth_scopes:
  - user
  - openid
  - email
  resources:
  - oauth2-resource
  - http://example.com
  - https://example.com
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  // This returns non-nullptr for token_secret and hmac_secret.
  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_THAT(
      result,
      HasStatusMessage(
          "invalid OAuth2 configuration: at most one of forward_bearer_token, "
          "preserve_authorization_header, or forward_id_token (when forwarding the ID token on "
          "the Authorization header) may be set, as they all use the Authorization header"));
}

// Builds a minimal valid OAuth2 config YAML with the given extra fields spliced in, then asserts
// that creating the filter factory fails with the expected status message.
void expectForwardIdTokenConfigError(const std::string& extra_config,
                                     const std::string& expected_message) {
  const std::string yaml = R"EOF(
config:
)EOF" + extra_config + R"EOF(
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_THAT(result, HasStatusMessage(expected_message));
}

constexpr absl::string_view kAuthorizationHeaderConflictMessage =
    "invalid OAuth2 configuration: at most one of forward_bearer_token, "
    "preserve_authorization_header, or forward_id_token (when forwarding the ID token on the "
    "Authorization header) may be set, as they all use the Authorization header";

TEST(ConfigTest, ForwardIdTokenOnAuthorizationHeaderConflictsWithForwardBearerToken) {
  expectForwardIdTokenConfigError("  forward_bearer_token: true\n"
                                  "  forward_id_token:\n"
                                  "    header: Authorization",
                                  std::string(kAuthorizationHeaderConflictMessage));
}

TEST(ConfigTest, ForwardIdTokenOnAuthorizationHeaderConflictsWithPreserveAuthorizationHeader) {
  expectForwardIdTokenConfigError("  preserve_authorization_header: true\n"
                                  "  forward_id_token:\n"
                                  "    header: authorization",
                                  std::string(kAuthorizationHeaderConflictMessage));
}

TEST(ConfigTest, ForwardIdTokenRejectsPseudoHeader) {
  expectForwardIdTokenConfigError(
      "  forward_id_token:\n"
      "    header: \":path\"",
      "invalid forward_id_token configuration: header ':path' can not be used to forward the ID "
      "token; pseudo-headers and the Host header are not allowed");
}

TEST(ConfigTest, ForwardIdTokenRejectsHostHeader) {
  expectForwardIdTokenConfigError(
      "  forward_id_token:\n"
      "    header: host",
      "invalid forward_id_token configuration: header 'host' can not be used to forward the ID "
      "token; pseudo-headers and the Host header are not allowed");
}

TEST(ConfigTest, ForwardIdTokenRejectsPassThroughMatcherOnSameHeader) {
  // Matching the pass-through rule on the forwarded ID token header (case-insensitively) is
  // rejected, since pass-through skips sanitization and would let a client spoof the ID token.
  expectForwardIdTokenConfigError(
      "  forward_id_token:\n"
      "    header: x-id-token\n"
      "  pass_through_matcher:\n"
      "  - name: X-Id-Token\n"
      "    present_match: true",
      "invalid forward_id_token configuration: pass_through_matcher can "
      "not match on the forwarded ID token header 'x-id-token'");
}

// A custom (non-Authorization) header for forward_id_token can coexist with forward_bearer_token.
TEST(ConfigTest, ForwardIdTokenOnCustomHeaderWithForwardBearerTokenIsValid) {
  const std::string yaml = R"EOF(
config:
  forward_bearer_token: true
  forward_id_token:
    header: x-id-token
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
    )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  EXPECT_OK(factory.createFilterFactoryFromProto(*proto_config, "stats", context));
}

TEST(ConfigTest, ValidSameSiteConfigs) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  cookie_configs:
    bearer_token_cookie_config:
      same_site: LAX
    oauth_hmac_cookie_config:
      same_site: STRICT
    oauth_expires_cookie_config:
      same_site: NONE
    id_token_cookie_config:
      same_site: STRICT
    refresh_token_cookie_config:
      same_site: LAX
    oauth_nonce_cookie_config:
      same_site: NONE
  )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_OK(result);
}

TEST(ConfigTest, MissingSameSiteConfigs) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  cookie_configs:
    bearer_token_cookie_config:
      same_site: LAX
    id_token_cookie_config:
      same_site: STRICT
    refresh_token_cookie_config:
      same_site: LAX
  )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_OK(result);
}

TEST(ConfigTest, NoCookieConfigs) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_OK(result);
}

TEST(ConfigTest, EndSessionEndpointWithOpenId) {
  const std::string yaml = R"EOF(
    config:
      token_endpoint:
        cluster: foo
        uri: oauth.com/token
        timeout: 3s
      credentials:
        client_id: "secret"
        token_secret:
          name: token
        hmac_secret:
          name: hmac
      authorization_endpoint: https://oauth.com/oauth/authorize/
      end_session_endpoint: https://oauth.com/oauth/logout
      auth_scopes: openid
      redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
      redirect_path_matcher:
        path:
          exact: /callback
      signout_path:
        path:
          exact: /signout
      )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_OK(result);
}

TEST(ConfigTest, EndSessionEndpointWithoutOpenId) {
  const std::string yaml = R"EOF(
    config:
      token_endpoint:
        cluster: foo
        uri: oauth.com/token
        timeout: 3s
      credentials:
        client_id: "secret"
        token_secret:
          name: token
        hmac_secret:
          name: hmac
      authorization_endpoint: https://oauth.com/oauth/authorize/
      end_session_endpoint: https://oauth.com/oauth/logout
      redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
      redirect_path_matcher:
        path:
          exact: /callback
      signout_path:
        path:
          exact: /signout
      )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_THAT(result,
              HasStatusMessage(
                  "OAuth2 filter: end session endpoint is only supported for OpenID Connect."));
}

TEST(ConfigTest, ValidCookieDomainAndPath) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
    cookie_domain: example.com
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  cookie_configs:
    bearer_token_cookie_config:
      path: /api/v1
    oauth_hmac_cookie_config:
      path: /oauth
  )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_OK(result);
}

TEST(ConfigTest, InvalidCookieDomain) {
  // Test domains with space, semicolon, and comma.
  const std::vector<std::string> invalid_domains = {"example .com", "example;.com", "example,com"};

  for (const auto& domain : invalid_domains) {
    const std::string yaml = fmt::format(R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
    cookie_domain: "{}"
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  )EOF",
                                         domain);

    OAuth2Config factory;
    ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
    TestUtility::loadFromYaml(yaml, *proto_config);
    NiceMock<Server::Configuration::MockFactoryContext> context;

    EXPECT_THROW_WITH_REGEX(factory.createFilterFactoryFromProto(*proto_config, "stats", context)
                                .status()
                                .IgnoreError(),
                            EnvoyException, "value does not match regex pattern");
  }
}

TEST(ConfigTest, InvalidCookiePath) {
  // Test paths that don't start with slash, or contain space, semicolon, or comma.
  const std::vector<std::string> invalid_paths = {"api/v1", "/api /v1", "/api;v1", "/api,v1"};

  for (const auto& path : invalid_paths) {
    const std::string yaml = fmt::format(R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  cookie_configs:
    bearer_token_cookie_config:
      path: "{}"
  )EOF",
                                         path);

    OAuth2Config factory;
    ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
    TestUtility::loadFromYaml(yaml, *proto_config);
    NiceMock<Server::Configuration::MockFactoryContext> context;

    EXPECT_THROW_WITH_REGEX(factory.createFilterFactoryFromProto(*proto_config, "stats", context)
                                .status()
                                .IgnoreError(),
                            EnvoyException, "value does not match regex pattern");
  }
}

TEST(ConfigTest, ValidPartitionedConfigs) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  cookie_configs:
    bearer_token_cookie_config:
      same_site: NONE
      partitioned: true
    oauth_hmac_cookie_config:
      same_site: NONE
      partitioned: true
    oauth_expires_cookie_config:
      same_site: NONE
      partitioned: true
    id_token_cookie_config:
      same_site: NONE
      partitioned: true
    refresh_token_cookie_config:
      same_site: NONE
      partitioned: true
    oauth_nonce_cookie_config:
      same_site: NONE
      partitioned: true
    code_verifier_cookie_config:
      same_site: NONE
      partitioned: true
  )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
  EXPECT_OK(result);
}

TEST(ConfigTest, ValidForwardAuthorizationQueryParameters) {
  const std::string yaml = R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  forward_authorization_query_parameters:
  - login_hint
  - domain_hint
  - ui_locales
  - prompt
  )EOF";

  OAuth2Config factory;
  ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
  TestUtility::loadFromYaml(yaml, *proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> context;
  context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

  NiceMock<Secret::MockSecretManager> secret_manager;
  ON_CALL(context.server_factory_context_, secretManager())
      .WillByDefault(ReturnRef(secret_manager));
  ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
      .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
          envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

  EXPECT_OK(factory.createFilterFactoryFromProto(*proto_config, "stats", context));
}

TEST(ConfigTest, DisallowedForwardAuthorizationQueryParameters) {
  const std::vector<std::string> disallowed_params = {
      "client_id",     "code_challenge", "code_challenge_method",
      "nonce",         "redirect_uri",   "request",
      "request_uri",   "resource",       "response_mode",
      "response_type", "scope",          "state",
      "SCOPE",         "Redirect_Uri",   "Client_Id",
  };

  for (const auto& param : disallowed_params) {
    const std::string yaml = fmt::format(R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  forward_authorization_query_parameters:
  - "{}"
  )EOF",
                                         param);

    OAuth2Config factory;
    ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
    TestUtility::loadFromYaml(yaml, *proto_config);
    NiceMock<Server::Configuration::MockFactoryContext> context;
    context.server_factory_context_.cluster_manager_.initializeClusters({"foo"}, {});

    NiceMock<Secret::MockSecretManager> secret_manager;
    ON_CALL(context.server_factory_context_, secretManager())
        .WillByDefault(ReturnRef(secret_manager));
    ON_CALL(secret_manager, findStaticGenericSecretProvider(_))
        .WillByDefault(Return(std::make_shared<Secret::GenericSecretConfigProviderImpl>(
            envoy::extensions::transport_sockets::tls::v3::GenericSecret())));

    const auto result = factory.createFilterFactoryFromProto(*proto_config, "stats", context);
    EXPECT_THAT(result, HasStatusMessage(fmt::format(
                            "OAuth2 filter: query parameter '{}' is reserved and cannot "
                            "be configured in forward_authorization_query_parameters.",
                            param)));
  }
}

TEST(ConfigTest, InvalidForwardAuthorizationQueryParametersProtoValidation) {
  const std::vector<std::string> invalid_yaml_lists = {
      "- \"\"",           "- login_hint\n  - login_hint",
      "- \"login=hint\"", "- \"login&hint\"",
      "- \"login#hint\"", "- \"login?hint\"",
      "- \"login hint\"",
  };

  for (const auto& list_yaml : invalid_yaml_lists) {
    const std::string yaml = fmt::format(R"EOF(
config:
  token_endpoint:
    cluster: foo
    uri: oauth.com/token
    timeout: 3s
  credentials:
    client_id: "secret"
    token_secret:
      name: token
    hmac_secret:
      name: hmac
  authorization_endpoint: https://oauth.com/oauth/authorize/
  redirect_uri: "%REQ(x-forwarded-proto)%://%REQ(:authority)%/callback"
  redirect_path_matcher:
    path:
      exact: /callback
  signout_path:
    path:
      exact: /signout
  forward_authorization_query_parameters:
  {}
  )EOF",
                                         list_yaml);

    OAuth2Config factory;
    ProtobufTypes::MessagePtr proto_config = factory.createEmptyConfigProto();
    TestUtility::loadFromYaml(yaml, *proto_config);
    NiceMock<Server::Configuration::MockFactoryContext> context;

    EXPECT_THROW(factory.createFilterFactoryFromProto(*proto_config, "stats", context)
                     .status()
                     .IgnoreError(),
                 EnvoyException);
  }
}

} // namespace Oauth2
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
