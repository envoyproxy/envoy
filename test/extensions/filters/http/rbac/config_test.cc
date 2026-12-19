#include "envoy/config/rbac/v3/rbac.pb.h"
#include "envoy/extensions/filters/http/rbac/v3/rbac.pb.h"
#include "envoy/extensions/filters/http/rbac/v3/rbac.pb.validate.h"

#include "source/extensions/filters/common/rbac/engine.h"
#include "source/extensions/filters/http/rbac/config.h"
#include "source/extensions/filters/http/rbac/rbac_filter.h"

#include "test/extensions/filters/common/rbac/extension_input.h"
#include "test/mocks/server/factory_context.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace RBACFilter {
namespace {

TEST(RoleBasedAccessControlFilterConfigFactoryTest, ValidProto) {
  envoy::config::rbac::v3::Policy policy;
  policy.add_permissions()->set_any(true);
  policy.add_principals()->set_any(true);
  envoy::extensions::filters::http::rbac::v3::RBAC config;
  (*config.mutable_rules()->mutable_policies())["foo"] = policy;

  NiceMock<Server::Configuration::MockFactoryContext> context;
  RoleBasedAccessControlFilterConfigFactory factory;
  Http::FilterFactoryCb cb = factory.createFilterFactoryFromProto(config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  EXPECT_CALL(filter_callbacks, addStreamDecoderFilter(_));
  cb(filter_callbacks);
}

TEST(RoleBasedAccessControlFilterConfigFactoryTest, ValidMatcherProto) {
  envoy::config::rbac::v3::Action action;
  action.set_name("foo");
  action.set_action(envoy::config::rbac::v3::RBAC::ALLOW);

  xds::type::matcher::v3::Matcher matcher;
  auto matcher_action = matcher.mutable_on_no_match()->mutable_action();
  matcher_action->set_name("action");
  std::ignore = matcher_action->mutable_typed_config()->PackFrom(action);
  envoy::extensions::filters::http::rbac::v3::RBAC config;
  *config.mutable_matcher() = matcher;

  NiceMock<Server::Configuration::MockFactoryContext> context;
  RoleBasedAccessControlFilterConfigFactory factory;
  Http::FilterFactoryCb cb = factory.createFilterFactoryFromProto(config, "stats", context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  EXPECT_CALL(filter_callbacks, addStreamDecoderFilter(_));
  cb(filter_callbacks);
}

TEST(RoleBasedAccessControlFilterConfigFactoryTest, EmptyProto) {
  RoleBasedAccessControlFilterConfigFactory factory;
  EXPECT_NE(nullptr,
            Envoy::Protobuf::DynamicCastMessage<envoy::extensions::filters::http::rbac::v3::RBAC>(
                factory.createEmptyConfigProto().get()));
}

TEST(RoleBasedAccessControlFilterConfigFactoryTest, EmptyRouteProto) {
  RoleBasedAccessControlFilterConfigFactory factory;
  EXPECT_NE(
      nullptr,
      Envoy::Protobuf::DynamicCastMessage<envoy::extensions::filters::http::rbac::v3::RBACPerRoute>(
          factory.createEmptyRouteConfigProto().get()));
}

TEST(RoleBasedAccessControlFilterConfigFactoryTest, InvalidMatcherProto) {
  xds::type::matcher::v3::Matcher matcher_proto{};
  TestUtility::loadFromYaml(R"EOF(
matcher_tree:
  input:
    name: source-ip
    typed_config:
      '@type': type.googleapis.com/envoy.type.matcher.v3.HttpResponseHeaderMatchInput
      header_name: foo
  exact_match_map:
    map:
      "bar":
        action:
          name: action
          typed_config:
            '@type': type.googleapis.com/envoy.config.rbac.v3.Action
            name: deny
)EOF",
                            matcher_proto);

  envoy::extensions::filters::http::rbac::v3::RBAC config{};
  *config.mutable_matcher() = matcher_proto;

  Stats::IsolatedStoreImpl store;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  EXPECT_THROW(std::ignore = std::make_shared<RoleBasedAccessControlFilterConfig>(
                   config, "test", *store.rootScope(), context,
                   ProtobufMessage::getStrictValidationVisitor()),
               Envoy::EnvoyException);

  config.clear_matcher();
  *config.mutable_shadow_matcher() = matcher_proto;
  EXPECT_THROW(std::ignore = std::make_shared<RoleBasedAccessControlFilterConfig>(
                   config, "test", *store.rootScope(), context,
                   ProtobufMessage::getStrictValidationVisitor()),
               Envoy::EnvoyException);
}

TEST(RoleBasedAccessControlFilterConfigFactoryTest, ExtensionInput) {
  envoy::extensions::filters::http::rbac::v3::RBAC config{};
  *config.mutable_matcher() = Filters::Common::RBAC::extensionInputMatcher("foo");

  Stats::IsolatedStoreImpl store;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  {
    Filters::Common::RBAC::TestExtensionInputFactory input_factory(
        Envoy::Matcher::DataInputStage::Unknown);
    EXPECT_THROW_WITH_REGEX(std::ignore = std::make_shared<RoleBasedAccessControlFilterConfig>(
                                config, "test", *store.rootScope(), context,
                                ProtobufMessage::getStrictValidationVisitor()),
                            Envoy::EnvoyException,
                            "RBAC HTTP filter cannot match on "
                            "'type.googleapis.com/google.protobuf.StringValue'");
  }
  for (const auto stage : {Envoy::Matcher::DataInputStage::Connection,
                           Envoy::Matcher::DataInputStage::RequestHeaders}) {
    Filters::Common::RBAC::TestExtensionInputFactory input_factory(stage);
    EXPECT_NO_THROW(std::ignore = std::make_shared<RoleBasedAccessControlFilterConfig>(
                        config, "test", *store.rootScope(), context,
                        ProtobufMessage::getStrictValidationVisitor()));
  }
}

// Built-in inputs outside the list are accepted when their stage is no later than the request
// headers.
TEST(RoleBasedAccessControlFilterConfigFactoryTest, BuiltInInputsWithStage) {
  Stats::IsolatedStoreImpl store;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  for (const absl::string_view input : {Filters::Common::RBAC::SourceTypeInputConfig,
                                        Filters::Common::RBAC::QueryParamInputConfig}) {
    envoy::extensions::filters::http::rbac::v3::RBAC config{};
    *config.mutable_matcher() = Filters::Common::RBAC::builtInInputMatcher(input);
    EXPECT_NO_THROW(std::ignore = std::make_shared<RoleBasedAccessControlFilterConfig>(
                        config, "test", *store.rootScope(), context,
                        ProtobufMessage::getStrictValidationVisitor()))
        << input;
  }
}

TEST(RoleBasedAccessControlFilterConfigFactoryTest, RouteSpecificConfig) {
  RoleBasedAccessControlFilterConfigFactory factory;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;

  ProtobufTypes::MessagePtr proto_config = factory.createEmptyRouteConfigProto();
  EXPECT_TRUE(proto_config.get());

  Router::RouteSpecificFilterConfigConstSharedPtr route_config =
      factory
          .createRouteSpecificFilterConfig(*proto_config, context,
                                           ProtobufMessage::getNullValidationVisitor())
          .value();
  EXPECT_TRUE(route_config.get());
}

TEST(RoleBasedAccessControlFilterConfigFactoryTest, ValidProtoWithServerContext) {
  envoy::config::rbac::v3::Policy policy;
  policy.add_permissions()->set_any(true);
  policy.add_principals()->set_any(true);
  envoy::extensions::filters::http::rbac::v3::RBAC config;
  (*config.mutable_rules()->mutable_policies())["foo"] = policy;

  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  RoleBasedAccessControlFilterConfigFactory factory;
  Server::Configuration::ExtraFactoryContext extra_context{context.messageValidationVisitor(),
                                                           "stats"};
  Http::FilterFactoryCb cb =
      factory.createHttpFilterFactoryFromProto(config, context, extra_context).value();
  Http::MockFilterChainFactoryCallbacks filter_callbacks;
  EXPECT_CALL(filter_callbacks, addStreamDecoderFilter(_));
  cb(filter_callbacks);
}

} // namespace
} // namespace RBACFilter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
