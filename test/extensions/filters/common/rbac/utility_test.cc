#include "envoy/config/rbac/v3/rbac.pb.h"
#include "envoy/extensions/rbac/matchers/upstream_ip_port/v3/upstream_ip_port_matcher.pb.h"
#include "envoy/extensions/rbac/principals/mtls_authenticated/v3/mtls_authenticated.pb.h"

#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/filters/common/rbac/utility.h"
#include "source/extensions/filters/http/rbac/rbac_filter.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace RBAC {
namespace {

TEST(ResponseDetail, ResponseDetail) {
  EXPECT_EQ(RBAC::responseDetail("abdfxy"), "rbac_access_denied_matched_policy[abdfxy]");
  EXPECT_EQ(RBAC::responseDetail("ab df  xy"), "rbac_access_denied_matched_policy[ab_df__xy]");
  EXPECT_EQ(RBAC::responseDetail("a \t\f\v\n\ry"), "rbac_access_denied_matched_policy[a______y]");
}

TEST(CreateEngine, IgnoreRules) {
  envoy::extensions::filters::http::rbac::v3::RBAC config;
  std::string yaml = R"EOF(
rules:
  action: ALLOW
matcher:
  on_no_match:
    action:
      name: action
      typed_config:
        "@type": type.googleapis.com/envoy.config.rbac.v3.Action
        name: none
        action: ALLOW
)EOF";
  TestUtility::loadFromYaml(yaml, config);

  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context;
  HttpFilters::RBACFilter::ActionValidationVisitor validation_visitor;
  EXPECT_LOG_CONTAINS("warn", "RBAC rules are ignored when matcher is configured",
                      createEngine(config, factory_context,
                                   ProtobufMessage::getStrictValidationVisitor(),
                                   validation_visitor));
}

TEST(CreateShadowEngine, IgnoreShadowRules) {
  envoy::extensions::filters::http::rbac::v3::RBAC config;
  std::string yaml = R"EOF(
shadow_rules:
  action: ALLOW
shadow_matcher:
  on_no_match:
    action:
      name: action
      typed_config:
        "@type": type.googleapis.com/envoy.config.rbac.v3.Action
        name: none
        action: ALLOW
)EOF";
  TestUtility::loadFromYaml(yaml, config);

  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context;
  HttpFilters::RBACFilter::ActionValidationVisitor validation_visitor;
  EXPECT_LOG_CONTAINS("warn", "RBAC shadow rules are ignored when shadow matcher is configured",
                      createShadowEngine(config, factory_context,
                                         ProtobufMessage::getStrictValidationVisitor(),
                                         validation_visitor));
}

void expectCounter(const Stats::Counter& counter, const std::string& name,
                   const std::string& tag_extracted_name,
                   const std::vector<std::pair<std::string, std::string>>& expected_tags) {
  EXPECT_EQ(name, counter.name());
  EXPECT_EQ(tag_extracted_name, counter.tagExtractedName());
  std::vector<std::pair<std::string, std::string>> tags;
  for (const Stats::Tag& tag : counter.tags()) {
    tags.emplace_back(tag.name_, tag.value_);
  }
  EXPECT_EQ(expected_tags, tags);
}

TEST(GenerateStats, NetworkFilterPrefixIsTagged) {
  Stats::IsolatedStoreImpl store;
  auto stats = generateStats("tcp.", "rules_", "", false, *store.rootScope());

  expectCounter(stats.allowed_, "tcp.rbac.rules_.allowed", "rbac.allowed",
                {{"envoy.rbac_prefix", "tcp"}, {"envoy.rbac_rules_prefix", "rules_"}});
  expectCounter(stats.shadow_allowed_, "tcp.rbac.shadow_allowed", "rbac.shadow_allowed",
                {{"envoy.rbac_prefix", "tcp"}});

  stats.incPolicyAllowed("foo");
  expectCounter(*TestUtility::findCounter(store, "tcp.rbac.rules_.policy.foo.allowed"),
                "tcp.rbac.rules_.policy.foo.allowed", "rbac.policy.allowed",
                {{"envoy.rbac_prefix", "tcp"},
                 {"envoy.rbac_rules_prefix", "rules_"},
                 {"envoy.rbac_policy_name", "foo"}});
}

TEST(GenerateStats, HttpFilterEmptyPrefix) {
  Stats::IsolatedStoreImpl store;
  auto stats = generateStats("", "", "shadow_", true, *store.rootScope());

  expectCounter(stats.allowed_, "rbac.allowed", "rbac.allowed", {});
  expectCounter(stats.shadow_allowed_, "rbac.shadow_.shadow_allowed", "rbac.shadow_allowed",
                {{"envoy.rbac_http_prefix", "shadow_"}});

  stats.incPolicyShadowAllowed("foo");
  expectCounter(*TestUtility::findCounter(store, "rbac.shadow_.policy.foo.shadow_allowed"),
                "rbac.shadow_.policy.foo.shadow_allowed", "rbac.policy.shadow_allowed",
                {{"envoy.rbac_http_prefix", "shadow_"}, {"envoy.rbac_policy_name", "foo"}});
}

TEST(GenerateStats, HttpFilterFlatPrefixIsPartOfBaseName) {
  Stats::IsolatedStoreImpl store;
  auto stats = generateStats("http.foo.", "rules_", "", true, *store.rootScope());

  // The flat parent prefix is not tagged but kept in the tag-extracted name.
  expectCounter(stats.denied_, "http.foo.rbac.rules_.denied", "http.foo.rbac.denied",
                {{"envoy.rbac_http_prefix", "rules_"}});
  expectCounter(stats.shadow_denied_, "http.foo.rbac.shadow_denied", "http.foo.rbac.shadow_denied",
                {});

  stats.incPolicyDenied("bar");
  expectCounter(*TestUtility::findCounter(store, "http.foo.rbac.rules_.policy.bar.denied"),
                "http.foo.rbac.rules_.policy.bar.denied", "http.foo.rbac.policy.denied",
                {{"envoy.rbac_http_prefix", "rules_"}, {"envoy.rbac_policy_name", "bar"}});
}

class TestMatcher : public Matcher {
public:
  bool matches(OptRef<const Network::Connection>, const Http::RequestHeaderMap&,
               const StreamInfo::StreamInfo&) const override {
    return true;
  }
};

class TestMatcherFactory : public MatcherExtensionFactory {
public:
  explicit TestMatcherFactory(CheckRequirements requirements) : requirements_(requirements) {}
  MatcherConstPtr create(const Protobuf::Message&, ProtobufMessage::ValidationVisitor&) override {
    return std::make_unique<TestMatcher>();
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::StringValue>();
  }
  std::string name() const override { return "test.rbac.matchers.connectionless"; }
  CheckRequirements requirements() const override { return requirements_; }

private:
  const CheckRequirements requirements_;
};

class TestPrincipalFactory : public PrincipalExtensionFactory {
public:
  MatcherConstPtr create(const envoy::config::core::v3::TypedExtensionConfig&,
                         Server::Configuration::CommonFactoryContext&) override {
    return std::make_unique<TestMatcher>();
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::StringValue>();
  }
  std::string name() const override { return "test.rbac.principals.connectionless"; }
  CheckRequirements requirements() const override {
    return {.connection = false, .request_headers = false, .upstream_host = false};
  }
};

envoy::config::rbac::v3::RBAC rulesWith(const envoy::config::rbac::v3::Permission& permission) {
  envoy::config::rbac::v3::RBAC rbac;
  auto& policy = (*rbac.mutable_policies())["foo"];
  *policy.add_permissions() = permission;
  policy.add_principals()->set_any(true);
  return rbac;
}

envoy::config::rbac::v3::RBAC rulesWith(const envoy::config::rbac::v3::Principal& principal) {
  envoy::config::rbac::v3::RBAC rbac;
  auto& policy = (*rbac.mutable_policies())["foo"];
  policy.add_permissions()->set_any(true);
  *policy.add_principals() = principal;
  return rbac;
}

envoy::config::core::v3::CidrRange cidr() {
  envoy::config::core::v3::CidrRange range;
  range.set_address_prefix("1.2.3.4");
  range.mutable_prefix_len()->set_value(32);
  return range;
}

TEST(ValidateConnectionlessRbacRules, AcceptsStreamInfoPermissions) {
  using Permission = envoy::config::rbac::v3::Permission;
  std::vector<Permission> permissions(7);
  permissions[0].set_any(true);
  *permissions[1].mutable_destination_ip() = cidr();
  permissions[2].set_destination_port(80);
  permissions[3].mutable_destination_port_range()->set_start(80);
  permissions[3].mutable_destination_port_range()->set_end(90);
  permissions[4].mutable_metadata()->mutable_filter()->assign("foo");
  permissions[5].mutable_sourced_metadata()->set_metadata_source(
      envoy::config::rbac::v3::MetadataSource::DYNAMIC);
  permissions[6].mutable_and_rules()->add_rules()->set_any(true);
  permissions[6]
      .mutable_and_rules()
      ->add_rules()
      ->mutable_or_rules()
      ->add_rules()
      ->mutable_not_rule()
      ->set_destination_port(81);
  for (const auto& permission : permissions) {
    EXPECT_OK(validateConnectionlessRbacRules(rulesWith(permission)));
  }
}

TEST(ValidateConnectionlessRbacRules, AcceptsStreamInfoPrincipals) {
  using Principal = envoy::config::rbac::v3::Principal;
  std::vector<Principal> principals(7);
  principals[0].set_any(true);
  *principals[1].mutable_remote_ip() = cidr();
  *principals[2].mutable_direct_remote_ip() = cidr();
  principals[3].mutable_metadata()->mutable_filter()->assign("foo");
  principals[4].mutable_sourced_metadata()->set_metadata_source(
      envoy::config::rbac::v3::MetadataSource::DYNAMIC);
  principals[5].mutable_filter_state()->set_key("key");
  principals[6].mutable_and_ids()->add_ids()->set_any(true);
  *principals[6]
       .mutable_and_ids()
       ->add_ids()
       ->mutable_or_ids()
       ->add_ids()
       ->mutable_not_id()
       ->mutable_remote_ip() = cidr();
  for (const auto& principal : principals) {
    EXPECT_OK(validateConnectionlessRbacRules(rulesWith(principal)));
  }
}

TEST(ValidateConnectionlessRbacRules, RejectsPermissions) {
  using Permission = envoy::config::rbac::v3::Permission;
  const std::vector<std::pair<std::string, std::function<void(Permission&)>>> cases = {
      {"header", [](Permission& p) { p.mutable_header()->set_name("x"); }},
      {"url_path", [](Permission& p) { p.mutable_url_path()->mutable_path()->set_exact("/"); }},
      {"uri_template",
       [](Permission& p) {
         std::ignore =
             p.mutable_uri_template()->mutable_typed_config()->PackFrom(Protobuf::StringValue());
       }},
      {"requested_server_name",
       [](Permission& p) { p.mutable_requested_server_name()->set_exact("x"); }},
      {"sourced_metadata",
       [](Permission& p) {
         p.mutable_sourced_metadata()->set_metadata_source(
             envoy::config::rbac::v3::MetadataSource::ROUTE);
       }},
      {"header (nested)",
       [](Permission& p) {
         p.mutable_and_rules()->add_rules()->set_any(true);
         p.mutable_and_rules()->add_rules()->mutable_header()->set_name("x");
       }},
      {"header (nested or)",
       [](Permission& p) { p.mutable_or_rules()->add_rules()->mutable_header()->set_name("x"); }},
      {"header (nested not)",
       [](Permission& p) { p.mutable_not_rule()->mutable_header()->set_name("x"); }},
  };
  for (const auto& [name, setter] : cases) {
    Permission permission;
    setter(permission);
    // The case name starts with the rejected field.
    const std::string field = name.substr(0, name.find(' '));
    EXPECT_THAT(validateConnectionlessRbacRules(rulesWith(permission)),
                StatusHelpers::HasStatusMessage(
                    testing::AllOf(testing::HasSubstr("'" + field),
                                   testing::HasSubstr("not supported without a connection"))))
        << name;
  }
}

TEST(ValidateConnectionlessRbacRules, RejectsUnsetPermission) {
  EXPECT_THAT(validateConnectionlessRbacRules(rulesWith(envoy::config::rbac::v3::Permission())),
              StatusHelpers::HasStatusMessage(testing::HasSubstr("'unset'")));
}

TEST(ValidateConnectionlessRbacRules, RejectsUnsetPrincipal) {
  EXPECT_THAT(validateConnectionlessRbacRules(rulesWith(envoy::config::rbac::v3::Principal())),
              StatusHelpers::HasStatusMessage(testing::HasSubstr("'unset'")));
}

TEST(ValidateConnectionlessRbacRules, RejectsPrincipals) {
  using Principal = envoy::config::rbac::v3::Principal;
  const std::vector<std::pair<std::string, std::function<void(Principal&)>>> cases = {
      {"source_ip", [](Principal& p) { *p.mutable_source_ip() = cidr(); }},
      {"authenticated", [](Principal& p) { p.mutable_authenticated(); }},
      {"header", [](Principal& p) { p.mutable_header()->set_name("x"); }},
      {"url_path", [](Principal& p) { p.mutable_url_path()->mutable_path()->set_exact("/"); }},
      {"sourced_metadata",
       [](Principal& p) {
         p.mutable_sourced_metadata()->set_metadata_source(
             envoy::config::rbac::v3::MetadataSource::ROUTE);
       }},
      {"source_ip (nested and)",
       [](Principal& p) { *p.mutable_and_ids()->add_ids()->mutable_source_ip() = cidr(); }},
      {"source_ip (nested or)",
       [](Principal& p) { *p.mutable_or_ids()->add_ids()->mutable_source_ip() = cidr(); }},
      {"source_ip (nested not)",
       [](Principal& p) { *p.mutable_not_id()->mutable_source_ip() = cidr(); }},
  };
  for (const auto& [name, setter] : cases) {
    Principal principal;
    setter(principal);
    // The case name starts with the rejected field.
    const std::string field = name.substr(0, name.find(' '));
    EXPECT_THAT(validateConnectionlessRbacRules(rulesWith(principal)),
                StatusHelpers::HasStatusMessage(
                    testing::AllOf(testing::HasSubstr("'" + field),
                                   testing::HasSubstr("not supported without a connection"))))
        << name;
  }
}

TEST(ValidateConnectionlessRbacRules, RejectsPolicyConditions) {
  envoy::config::rbac::v3::RBAC rbac = rulesWith(envoy::config::rbac::v3::Permission());
  rbac.mutable_policies()->at("foo").mutable_condition()->mutable_call_expr()->set_function("x");
  EXPECT_THAT(validateConnectionlessRbacRules(rbac),
              StatusHelpers::HasStatusMessage(
                  testing::HasSubstr("conditions are not supported without a connection")));

  envoy::config::rbac::v3::RBAC checked = rulesWith(envoy::config::rbac::v3::Permission());
  checked.mutable_policies()->at("foo").mutable_checked_condition();
  EXPECT_THAT(validateConnectionlessRbacRules(checked),
              StatusHelpers::HasStatusMessage(
                  testing::HasSubstr("conditions are not supported without a connection")));
}

TEST(ValidateConnectionlessRbacRules, InTreeExtensions) {
  envoy::config::rbac::v3::Permission permission;
  permission.mutable_matcher()->set_name("envoy.rbac.matchers.upstream_ip_port");
  std::ignore = permission.mutable_matcher()->mutable_typed_config()->PackFrom(
      envoy::extensions::rbac::matchers::upstream_ip_port::v3::UpstreamIpPortMatcher());
  EXPECT_THAT(validateConnectionlessRbacRules(rulesWith(permission)),
              StatusHelpers::HasStatusMessage(testing::HasSubstr(
                  "RBAC extension 'envoy.rbac.matchers.upstream_ip_port' is not supported")));

  envoy::config::rbac::v3::Principal principal;
  principal.mutable_custom()->set_name("envoy.rbac.principals.mtls_authenticated");
  std::ignore = principal.mutable_custom()->mutable_typed_config()->PackFrom(
      envoy::extensions::rbac::principals::mtls_authenticated::v3::Config());
  EXPECT_THAT(validateConnectionlessRbacRules(rulesWith(principal)),
              StatusHelpers::HasStatusMessage(testing::HasSubstr(
                  "RBAC extension 'envoy.rbac.principals.mtls_authenticated' is not supported")));
}

TEST(ValidateConnectionlessRbacRules, ConnectionlessExtensions) {
  TestMatcherFactory matcher_factory({false, false, false});
  Registry::InjectFactory<MatcherExtensionFactory> matcher_injection(matcher_factory);
  TestPrincipalFactory principal_factory;
  Registry::InjectFactory<PrincipalExtensionFactory> principal_injection(principal_factory);

  envoy::config::rbac::v3::Permission permission;
  permission.mutable_matcher()->set_name("test.rbac.matchers.connectionless");
  std::ignore =
      permission.mutable_matcher()->mutable_typed_config()->PackFrom(Protobuf::StringValue());
  EXPECT_OK(validateConnectionlessRbacRules(rulesWith(permission)));

  envoy::config::rbac::v3::Principal principal;
  principal.mutable_custom()->set_name("test.rbac.principals.connectionless");
  std::ignore =
      principal.mutable_custom()->mutable_typed_config()->PackFrom(Protobuf::StringValue());
  EXPECT_OK(validateConnectionlessRbacRules(rulesWith(principal)));
}

TEST(ValidateConnectionlessRbacRules, UnknownExtensionIsAccepted) {
  envoy::config::rbac::v3::Permission permission;
  permission.mutable_matcher()->set_name("test.rbac.matchers.unknown");
  std::ignore =
      permission.mutable_matcher()->mutable_typed_config()->PackFrom(Protobuf::StringValue());
  EXPECT_OK(validateConnectionlessRbacRules(rulesWith(permission)));

  envoy::config::rbac::v3::Principal principal;
  principal.mutable_custom()->set_name("test.rbac.principals.unknown");
  std::ignore =
      principal.mutable_custom()->mutable_typed_config()->PackFrom(Protobuf::StringValue());
  EXPECT_OK(validateConnectionlessRbacRules(rulesWith(principal)));
}

} // namespace
} // namespace RBAC
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
