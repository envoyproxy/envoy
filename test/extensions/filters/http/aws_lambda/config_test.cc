#include "envoy/extensions/filters/http/aws_lambda/v3/aws_lambda.pb.h"
#include "envoy/extensions/filters/http/aws_lambda/v3/aws_lambda.pb.validate.h"

#include "source/extensions/filters/http/aws_lambda/aws_lambda_filter.h"
#include "source/extensions/filters/http/aws_lambda/config.h"

#include "test/mocks/server/factory_context.h"
#include "test/test_common/environment.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::HasStatusMessage;
using testing::_;
using testing::Return;
using ::testing::Truly;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AwsLambdaFilter {
namespace {

using LambdaConfig = envoy::extensions::filters::http::aws_lambda::v3::Config;
using LambdaPerRouteConfig = envoy::extensions::filters::http::aws_lambda::v3::PerRouteConfig;

class AwsLambdaFilterFactoryWrapper : public AwsLambdaFilterFactory {
public:
  using AwsLambdaFilterFactory::getCredentialsProvider;
};

TEST(AwsLambdaFilterConfigTest, ValidConfigCreatesFilter) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
payload_passthrough: true
invocation_mode: asynchronous
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  auto has_expected_settings = [](std::shared_ptr<Envoy::Http::StreamFilter> stream_filter) {
    auto filter = std::static_pointer_cast<Filter>(stream_filter);
    const auto& settings = filter->settingsForTest();
    return settings.payloadPassthrough() &&
           settings.invocationMode() == InvocationMode::Asynchronous;
  };

  EXPECT_CALL(filter_callbacks, addStreamFilter(Truly(has_expected_settings)));
  cb(filter_callbacks);
}

/**
 * The default for passthrough is false.
 * The default for invocation_mode is Synchronous.
 */
TEST(AwsLambdaFilterConfigTest, ValidConfigVerifyDefaults) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  auto has_expected_settings = [](std::shared_ptr<Envoy::Http::StreamFilter> stream_filter) {
    auto filter = std::static_pointer_cast<Filter>(stream_filter);
    const auto& settings = filter->settingsForTest();
    return settings.payloadPassthrough() == false &&
           settings.invocationMode() == InvocationMode::Synchronous;
  };

  EXPECT_CALL(filter_callbacks, addStreamFilter(Truly(has_expected_settings)));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, ValidPerRouteConfigCreatesFilter) {
  const std::string yaml = R"EOF(
  invoke_config:
    arn: "arn:aws:lambda:region:424242:function:fun"
    payload_passthrough: true
  )EOF";

  LambdaPerRouteConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;

  auto route_specific_config_ptr =
      factory
          .createRouteSpecificFilterConfig(proto_config, context,
                                           ProtobufMessage::getStrictValidationVisitor())
          .value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  ASSERT_NE(route_specific_config_ptr, nullptr);
  auto filter_settings_ptr =
      std::static_pointer_cast<const FilterSettings>(route_specific_config_ptr);
  EXPECT_TRUE(filter_settings_ptr->payloadPassthrough());
  EXPECT_EQ(InvocationMode::Synchronous, filter_settings_ptr->invocationMode());
}

TEST(AwsLambdaFilterConfigTest, InvalidARN) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:fun"
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  auto status_or = factory.createFilterFactoryFromProto(proto_config, "stats", context);
  EXPECT_THAT(status_or,
              HasStatusMessage("aws_lambda_filter: Invalid ARN: arn:aws:lambda:region:424242:fun"));
}

TEST(AwsLambdaFilterConfigTest, PerRouteConfigWithInvalidARN) {
  const std::string yaml = R"EOF(
  invoke_config:
    arn: "arn:aws:lambda:region:424242:fun"
    payload_passthrough: true
  )EOF";

  LambdaPerRouteConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;

  auto status_or = factory.createRouteSpecificFilterConfig(
      proto_config, context, ProtobufMessage::getStrictValidationVisitor());
  EXPECT_THAT(status_or,
              HasStatusMessage("aws_lambda_filter: Invalid ARN: arn:aws:lambda:region:424242:fun"));
}

TEST(AwsLambdaFilterConfigTest, AsynchrnousPerRouteConfig) {
  const std::string yaml = R"EOF(
  invoke_config:
    arn: "arn:aws:lambda:region:424242:function:fun"
    payload_passthrough: false
    invocation_mode: asynchronous
  )EOF";

  LambdaPerRouteConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;

  auto route_specific_config_ptr =
      factory
          .createRouteSpecificFilterConfig(proto_config, context,
                                           ProtobufMessage::getStrictValidationVisitor())
          .value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  ASSERT_NE(route_specific_config_ptr, nullptr);
  auto filter_settings_ptr =
      std::static_pointer_cast<const FilterSettings>(route_specific_config_ptr);
  EXPECT_FALSE(filter_settings_ptr->payloadPassthrough());
  EXPECT_EQ(InvocationMode::Asynchronous, filter_settings_ptr->invocationMode());
}

TEST(AwsLambdaFilterConfigTest, UpstreamFactoryTest) {

  auto* factory =
      Registry::FactoryRegistry<Server::Configuration::UpstreamHttpFilterConfigFactory>::getFactory(
          "envoy.filters.http.aws_lambda");
  ASSERT_NE(factory, nullptr);
}

TEST(AwsLambdaFilterConfigTest, ValidConfigWithProfileCreatesFilter) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
payload_passthrough: true
invocation_mode: asynchronous
credentials_profile: test_profile
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  auto has_expected_settings = [](std::shared_ptr<Envoy::Http::StreamFilter> stream_filter) {
    auto filter = std::static_pointer_cast<Filter>(stream_filter);
    const auto& settings = filter->settingsForTest();

    return settings.payloadPassthrough() &&
           settings.invocationMode() == InvocationMode::Asynchronous;
  };
  EXPECT_CALL(filter_callbacks, addStreamFilter(Truly(has_expected_settings)));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, ValidConfigWithCredentialsCreatesFilter) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
payload_passthrough: true
invocation_mode: asynchronous
credentials:
  access_key_id: config_kid
  secret_access_key: config_Key
  session_token: config_token
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  auto has_expected_settings = [](std::shared_ptr<Envoy::Http::StreamFilter> stream_filter) {
    auto filter = std::static_pointer_cast<Filter>(stream_filter);
    const auto& settings = filter->settingsForTest();

    return settings.payloadPassthrough() &&
           settings.invocationMode() == InvocationMode::Asynchronous;
  };
  EXPECT_CALL(filter_callbacks, addStreamFilter(Truly(has_expected_settings)));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, ValidConfigWithCredentialsOptionalSessionTokenCreatesFilter) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
payload_passthrough: true
invocation_mode: asynchronous
credentials:
  access_key_id: config_kid
  secret_access_key: config_Key
)EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  auto has_expected_settings = [](std::shared_ptr<Envoy::Http::StreamFilter> stream_filter) {
    auto filter = std::static_pointer_cast<Filter>(stream_filter);
    const auto& settings = filter->settingsForTest();

    return settings.payloadPassthrough() &&
           settings.invocationMode() == InvocationMode::Asynchronous;
  };
  EXPECT_CALL(filter_callbacks, addStreamFilter(Truly(has_expected_settings)));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, GetProviderShoudPrioritizeCredentialsOverOtherOptions) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
payload_passthrough: true
invocation_mode: asynchronous
credentials_profile: test_profile
credentials:
  access_key_id: config_kid
  secret_access_key: config_Key
  session_token: config_token
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactoryWrapper factory;

  auto chain =
      factory.getCredentialsProvider(proto_config, context.serverFactoryContext(), "region");
  ASSERT_TRUE(chain.ok());
  // hardwired credentials are set in provider configuration
  auto credentials = chain.value()->chainGetCredentials();
  EXPECT_EQ(credentials.accessKeyId().value(), "config_kid");
  EXPECT_EQ(credentials.secretAccessKey().value(), "config_Key");
  EXPECT_EQ(credentials.sessionToken().value(), "config_token");
}

TEST(AwsLambdaFilterConfigTest, GetProviderShouldPrioritizeProfileIfNoCredentials) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
payload_passthrough: true
invocation_mode: asynchronous
credentials_profile: test_profile
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  AwsLambdaFilterFactoryWrapper factory;

  auto chain = factory.getCredentialsProvider(proto_config, context_, "region");
  ASSERT_TRUE(chain.ok());

  const char CREDENTIALS_FILE_CONTENTS[] =
      R"(
[default]
aws_access_key_id=default_access_key
aws_secret_access_key=default_secret
aws_session_token=default_token

[test_profile]
aws_access_key_id = profile4_access_key
aws_secret_access_key = profile4_secret
aws_session_token = profile4_token
)";
  const char CREDENTIALS_FILE[] = "test-profile";

  auto file_path =
      TestEnvironment::writeStringToFileForTest(CREDENTIALS_FILE, CREDENTIALS_FILE_CONTENTS);
  TestEnvironment::setEnvVar("AWS_SHARED_CREDENTIALS_FILE", file_path, 1);
  EXPECT_CALL(context_.api_.file_system_, fileReadToEnd(file_path))
      .WillRepeatedly(Return(CREDENTIALS_FILE_CONTENTS));

  // test_profile is set in provider configuration
  const auto credentials = chain.value()->chainGetCredentials();
  EXPECT_EQ("profile4_access_key", credentials.accessKeyId().value());
  EXPECT_EQ("profile4_secret", credentials.secretAccessKey().value());
  EXPECT_EQ("profile4_token", credentials.sessionToken().value());
}

TEST(AwsLambdaFilterConfigTest, GetProviderShoudReturnLegacyChainIfNoProfileNorCredentials) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
payload_passthrough: true
invocation_mode: asynchronous
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  AwsLambdaFilterFactoryWrapper factory;

  auto chain = factory.getCredentialsProvider(proto_config, context_, "region");
  ASSERT_TRUE(chain.ok());

  const char CREDENTIALS_FILE_CONTENTS[] =
      R"(
[default]
aws_access_key_id=default_access_key
aws_secret_access_key=default_secret
aws_session_token=default_token

[test_profile]
aws_access_key_id = profile4_access_key
aws_secret_access_key = profile4_secret
aws_session_token = profile4_token
)";
  const char CREDENTIALS_FILE[] = "test-profile";

  auto file_path =
      TestEnvironment::writeStringToFileForTest(CREDENTIALS_FILE, CREDENTIALS_FILE_CONTENTS);
  TestEnvironment::setEnvVar("AWS_SHARED_CREDENTIALS_FILE", file_path, 1);
  EXPECT_CALL(context_.api_.file_system_, fileReadToEnd(file_path))
      .WillRepeatedly(Return(CREDENTIALS_FILE_CONTENTS));

  // Default Credentials Provider chain will always return credentials from default profile
  const auto credentials = chain.value()->chainGetCredentials();
  EXPECT_EQ("default_access_key", credentials.accessKeyId().value());
  EXPECT_EQ("default_secret", credentials.secretAccessKey().value());
  EXPECT_EQ("default_token", credentials.sessionToken().value());
}

TEST(AwsLambdaFilterConfigTest, ValidConfigCreatesFilterWithServerContext) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
payload_passthrough: true
invocation_mode: asynchronous
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;
  Server::Configuration::ExtraFactoryContext extra_context{context.messageValidationVisitor(),
                                                           "stats"};

  Http::FilterFactoryCb cb =
      factory.createHttpFilterFactoryFromProto(proto_config, context, extra_context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  auto has_expected_settings = [](std::shared_ptr<Envoy::Http::StreamFilter> stream_filter) {
    auto filter = std::static_pointer_cast<Filter>(stream_filter);
    const auto& settings = filter->settingsForTest();
    return settings.payloadPassthrough() &&
           settings.invocationMode() == InvocationMode::Asynchronous;
  };

  EXPECT_CALL(filter_callbacks, addStreamFilter(Truly(has_expected_settings)));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, ConfigWithExcludedHeaders) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:us-west-2:424242:function:fun"
payload_passthrough: true
match_excluded_headers:
  - prefix: x-amzn
  - exact: foo
  - exact: bar
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  LambdaConfig expected_config;
  expected_config.set_arn("arn:aws:lambda:us-west-2:424242:function:fun");
  expected_config.set_payload_passthrough(true);
  expected_config.add_match_excluded_headers()->set_prefix("x-amzn");
  expected_config.add_match_excluded_headers()->set_exact("foo");
  expected_config.add_match_excluded_headers()->set_exact("bar");

  Protobuf::util::MessageDifferencer differencer;
  differencer.set_message_field_comparison(Protobuf::util::MessageDifferencer::EQUAL);
  differencer.set_repeated_field_comparison(Protobuf::util::MessageDifferencer::AS_SET);
  EXPECT_TRUE(differencer.Compare(expected_config, proto_config));

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  EXPECT_CALL(filter_callbacks, addStreamFilter(_));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, ConfigWithIncludedHeaders) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:us-west-2:424242:function:fun"
payload_passthrough: true
match_included_headers:
  - prefix: x-custom
  - exact: user-agent
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  LambdaConfig expected_config;
  expected_config.set_arn("arn:aws:lambda:us-west-2:424242:function:fun");
  expected_config.set_payload_passthrough(true);
  expected_config.add_match_included_headers()->set_prefix("x-custom");
  expected_config.add_match_included_headers()->set_exact("user-agent");

  Protobuf::util::MessageDifferencer differencer;
  differencer.set_message_field_comparison(Protobuf::util::MessageDifferencer::EQUAL);
  differencer.set_repeated_field_comparison(Protobuf::util::MessageDifferencer::AS_SET);
  EXPECT_TRUE(differencer.Compare(expected_config, proto_config));

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  EXPECT_CALL(filter_callbacks, addStreamFilter(_));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, PerRouteConfigWithExcludedHeaders) {
  const std::string yaml = R"EOF(
  invoke_config:
    arn: "arn:aws:lambda:us-west-2:424242:function:fun"
    payload_passthrough: true
    match_excluded_headers:
      - prefix: x-amzn
      - exact: x-custom-header
  )EOF";

  LambdaPerRouteConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;

  auto route_specific_config_ptr =
      factory
          .createRouteSpecificFilterConfig(proto_config, context,
                                           ProtobufMessage::getStrictValidationVisitor())
          .value();
  ASSERT_NE(route_specific_config_ptr, nullptr);
}

TEST(AwsLambdaFilterConfigTest, PerRouteConfigWithIncludedHeaders) {
  const std::string yaml = R"EOF(
  invoke_config:
    arn: "arn:aws:lambda:us-west-2:424242:function:fun"
    payload_passthrough: true
    match_included_headers:
      - prefix: x-custom
      - exact: authorization
  )EOF";

  LambdaPerRouteConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;

  auto route_specific_config_ptr =
      factory
          .createRouteSpecificFilterConfig(proto_config, context,
                                           ProtobufMessage::getStrictValidationVisitor())
          .value();
  ASSERT_NE(route_specific_config_ptr, nullptr);
}

TEST(AwsLambdaFilterConfigTest, CredentialProviderInlineCredential) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:region:424242:function:fun"
credential_provider:
  inline_credential:
    access_key_id: inline_kid
    secret_access_key: inline_key
    session_token: inline_token
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactoryWrapper factory;

  auto chain =
      factory.getCredentialsProvider(proto_config, context.serverFactoryContext(), "region");
  ASSERT_TRUE(chain.ok());
  const auto credentials = chain.value()->chainGetCredentials();
  EXPECT_EQ(credentials.accessKeyId().value(), "inline_kid");
  EXPECT_EQ(credentials.secretAccessKey().value(), "inline_key");
  EXPECT_EQ(credentials.sessionToken().value(), "inline_token");

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  EXPECT_CALL(filter_callbacks, addStreamFilter(_));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, CredentialProviderAssumeRole) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:us-west-2:424242:function:fun"
credential_provider:
  custom_credential_provider_chain: true
  assume_role_credential_provider:
    role_arn: arn:aws:iam::123456789012:role/role-name
    role_session_name: lambda-session
    external_id: external-id
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  EXPECT_CALL(filter_callbacks, addStreamFilter(_));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, CredentialProviderAssumeRoleWithWebIdentity) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:us-west-2:424242:function:fun"
credential_provider:
  assume_role_with_web_identity_provider:
    web_identity_token_data_source:
      inline_string: this-is-token
    role_arn: arn:aws:iam::123456789012:role/role-name
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  Http::FilterFactoryCb cb =
      factory.createFilterFactoryFromProto(proto_config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  EXPECT_CALL(filter_callbacks, addStreamFilter(_));
  cb(filter_callbacks);
}

TEST(AwsLambdaFilterConfigTest, PerRouteConfigWithCredentialProviderAssumeRole) {
  const std::string yaml = R"EOF(
  invoke_config:
    arn: "arn:aws:lambda:us-west-2:424242:function:fun"
    credential_provider:
      custom_credential_provider_chain: true
      assume_role_credential_provider:
        role_arn: arn:aws:iam::123456789012:role/role-name
  )EOF";

  LambdaPerRouteConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;

  auto route_specific_config_ptr =
      factory
          .createRouteSpecificFilterConfig(proto_config, context,
                                           ProtobufMessage::getStrictValidationVisitor())
          .value();
  ASSERT_NE(route_specific_config_ptr, nullptr);
}

TEST(AwsLambdaFilterConfigTest, CredentialProviderTakesPrecedenceOverLegacyOptions) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:us-west-2:424242:function:fun"
credentials_profile: test_profile
credentials:
  access_key_id: config_kid
  secret_access_key: config_Key
  session_token: config_token
credential_provider:
  inline_credential:
    access_key_id: inline_kid
    secret_access_key: inline_key
    session_token: inline_token
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactoryWrapper factory;

  auto chain =
      factory.getCredentialsProvider(proto_config, context.serverFactoryContext(), "region");
  ASSERT_TRUE(chain.ok());
  // credential_provider wins, credentials and credentials_profile are ignored.
  const auto credentials = chain.value()->chainGetCredentials();
  EXPECT_EQ(credentials.accessKeyId().value(), "inline_kid");
  EXPECT_EQ(credentials.secretAccessKey().value(), "inline_key");
  EXPECT_EQ(credentials.sessionToken().value(), "inline_token");
}

TEST(AwsLambdaFilterConfigTest, PerRouteCredentialProviderTakesPrecedenceOverProfile) {
  const std::string yaml = R"EOF(
  invoke_config:
    arn: "arn:aws:lambda:us-west-2:424242:function:fun"
    credentials_profile: test_profile
    credential_provider:
      custom_credential_provider_chain: true
      assume_role_credential_provider:
        role_arn: arn:aws:iam::123456789012:role/role-name
  )EOF";

  LambdaPerRouteConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;

  auto route_specific_config_ptr =
      factory
          .createRouteSpecificFilterConfig(proto_config, context,
                                           ProtobufMessage::getStrictValidationVisitor())
          .value();
  ASSERT_NE(route_specific_config_ptr, nullptr);
}

TEST(AwsLambdaFilterConfigTest, InvalidCustomCredentialProviderChainIsRejected) {
  const std::string yaml = R"EOF(
arn: "arn:aws:lambda:us-west-2:424242:function:fun"
credential_provider:
  custom_credential_provider_chain: true
  )EOF";

  LambdaConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> context;
  AwsLambdaFilterFactory factory;

  EXPECT_THAT(factory.createFilterFactoryFromProto(proto_config, "stats", context).status(),
              HasStatusMessage(
                  "Custom credential provider chain must have at least one credential provider"));
}

TEST(AwsLambdaFilterConfigTest, PerRouteInvalidCustomCredentialProviderChainIsRejected) {
  const std::string yaml = R"EOF(
  invoke_config:
    arn: "arn:aws:lambda:us-west-2:424242:function:fun"
    credential_provider:
      custom_credential_provider_chain: true
  )EOF";

  LambdaPerRouteConfig proto_config;
  TestUtility::loadFromYamlAndValidate(yaml, proto_config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  AwsLambdaFilterFactory factory;

  EXPECT_THAT(factory
                  .createRouteSpecificFilterConfig(proto_config, context,
                                                   ProtobufMessage::getStrictValidationVisitor())
                  .status(),
              HasStatusMessage(
                  "Custom credential provider chain must have at least one credential provider"));
}

} // namespace
} // namespace AwsLambdaFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
