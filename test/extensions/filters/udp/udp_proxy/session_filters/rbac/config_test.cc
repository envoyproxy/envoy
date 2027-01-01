#include <string>
#include <vector>

#include "envoy/common/exception.h"
#include "envoy/config/rbac/v3/rbac.pb.h"
#include "envoy/extensions/filters/udp/udp_proxy/session/rbac/v3/rbac.pb.h"
#include "envoy/registry/registry.h"
#include "envoy/server/filter_config.h"

#include "source/extensions/filters/udp/udp_proxy/session_filters/rbac/config.h"
#include "source/extensions/filters/udp/udp_proxy/session_filters/rbac/rbac_filter.h"

#include "test/mocks/server/factory_context.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::HasSubstr;
using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace UdpFilters {
namespace UdpProxy {
namespace SessionFilters {
namespace RBACFilter {
namespace {

constexpr absl::string_view kFilterName = "envoy.filters.udp.session.rbac";

class MockChainCallbacks : public Network::UdpSessionFilterChainFactoryCallbacks {
public:
  MOCK_METHOD(void, addReadFilter, (Network::UdpSessionReadFilterSharedPtr filter));
  MOCK_METHOD(void, addWriteFilter, (Network::UdpSessionWriteFilterSharedPtr filter));
  MOCK_METHOD(void, addFilter, (Network::UdpSessionFilterSharedPtr filter));
};

struct RejectedCase {
  std::string name;
  // Policy body: the permissions and principals of a policy named "foo".
  std::string policy;
  std::string error;
};

class RbacConfigTest : public testing::Test {
public:
  Server::Configuration::NamedUdpSessionFilterConfigFactory& factory() {
    auto* factory = Registry::FactoryRegistry<
        Server::Configuration::NamedUdpSessionFilterConfigFactory>::getFactory(kFilterName);
    EXPECT_NE(nullptr, factory);
    return *factory;
  }

  void create(const RbacConfig& config) {
    std::ignore = factory().createFilterFactoryFromProto(config, context_);
  }

  RbacConfig load(const std::string& yaml) {
    RbacConfig config;
    TestUtility::loadFromYaml(yaml, config);
    return config;
  }

  // Expects both rules and shadow_rules to reject the policy.
  void expectPolicyRejected(const RejectedCase& rejected) {
    SCOPED_TRACE(rejected.name);
    for (const std::string field : {"rules", "shadow_rules"}) {
      SCOPED_TRACE(field);
      const std::string yaml = fmt::format(R"EOF(
stat_prefix: test
{}:
  action: ALLOW
  policies:
    foo:
{}
)EOF",
                                           field, rejected.policy);
      EXPECT_THROW_WITH_REGEX(create(load(yaml)), EnvoyException, rejected.error);
    }
  }

  NiceMock<Server::Configuration::MockFactoryContext> context_;
};

// The factory is registered under the documented name and the type URL of the config.
TEST_F(RbacConfigTest, FactoryRegistration) {
  EXPECT_EQ(kFilterName, factory().name());
  EXPECT_EQ("envoy.extensions.filters.udp.udp_proxy.session.rbac.v3.RBAC",
            factory().createEmptyConfigProto()->GetDescriptor()->full_name());
}

// A valid config creates a read filter on the session filter chain.
TEST_F(RbacConfigTest, CreatesReadFilter) {
  const auto config = load(R"EOF(
stat_prefix: test
rules:
  action: ALLOW
  policies:
    foo:
      permissions:
      - any: true
      principals:
      - remote_ip: {address_prefix: 10.0.0.0, prefix_len: 8}
)EOF");

  auto cb = factory().createFilterFactoryFromProto(config, context_);
  NiceMock<MockChainCallbacks> callbacks;
  EXPECT_CALL(callbacks, addReadFilter(_));
  EXPECT_CALL(callbacks, addWriteFilter(_)).Times(0);
  EXPECT_CALL(callbacks, addFilter(_)).Times(0);
  cb(callbacks);
}

// A config with neither rules nor matcher is valid.
TEST_F(RbacConfigTest, EmptyRulesAccepted) {
  const auto config = load("stat_prefix: test");

  auto cb = factory().createFilterFactoryFromProto(config, context_);
  NiceMock<MockChainCallbacks> callbacks;
  EXPECT_CALL(callbacks, addReadFilter(_));
  cb(callbacks);
}

// Each kind of unsupported check is rejected in rules and shadow_rules.
TEST_F(RbacConfigTest, UnsupportedChecksRejected) {
  const std::vector<RejectedCase> cases = {
      {"header permission",
       R"EOF(
      permissions:
      - header: {name: key, string_match: {exact: value}}
      principals:
      - any: true
)EOF",
       "'header' is not supported without a connection"},
      {"authenticated principal",
       R"EOF(
      permissions:
      - any: true
      principals:
      - authenticated: {principal_name: {exact: client}}
)EOF",
       "'authenticated' is not supported without a connection"},
      {"policy condition",
       R"EOF(
      permissions:
      - any: true
      principals:
      - any: true
      condition:
        const_expr: {bool_value: true}
)EOF",
       "RBAC policy 'foo': conditions are not supported without a connection"},
      {"mtls_authenticated principal extension",
       R"EOF(
      permissions:
      - any: true
      principals:
      - custom:
          name: envoy.rbac.principals.mtls_authenticated
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.rbac.principals.mtls_authenticated.v3.Config
)EOF",
       "RBAC extension 'envoy.rbac.principals.mtls_authenticated' is not supported"},
  };

  for (const auto& rejected : cases) {
    expectPolicyRejected(rejected);
  }
}

// The supported checks are accepted in rules and shadow_rules.
TEST_F(RbacConfigTest, SupportedChecksAccepted) {
  for (const std::string field : {"rules", "shadow_rules"}) {
    SCOPED_TRACE(field);
    const auto config = load(fmt::format(R"EOF(
stat_prefix: test
{}:
  action: ALLOW
  policies:
    foo:
      permissions:
      - or_rules:
          rules:
          - any: true
          - destination_ip: {{address_prefix: 10.0.0.0, prefix_len: 8}}
          - destination_port: 53
          - destination_port_range: {{start: 50, end: 60}}
          - not_rule: {{destination_port: 80}}
      principals:
      - or_ids:
          ids:
          - direct_remote_ip: {{address_prefix: 10.0.0.0, prefix_len: 8}}
          - remote_ip: {{address_prefix: 10.0.0.0, prefix_len: 8}}
          - filter_state: {{key: k, string_match: {{exact: v}}}}
          - sourced_metadata:
              metadata_matcher:
                filter: envoy.test
                path: [{{key: a}}]
                value: {{string_match: {{exact: b}}}}
              metadata_source: DYNAMIC
)EOF",
                                         field));
    create(config);
  }
}

std::string matcherWithInput(const std::string& input_name, const std::string& input_type,
                             const std::string& input_config = "") {
  return fmt::format(R"EOF(
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: {}
            typed_config:
              "@type": type.googleapis.com/{}
{}
          value_match:
            exact: x
      on_match:
        action:
          name: action
          typed_config:
            "@type": type.googleapis.com/envoy.config.rbac.v3.Action
            name: foo
            action: ALLOW
)EOF",
                     input_name, input_type, input_config);
}

// Matcher inputs that a UDP session has are accepted in matcher and shadow_matcher.
TEST_F(RbacConfigTest, AllowedMatcherInputsAccepted) {
  const std::vector<std::pair<std::string, std::string>> inputs = {
      {"destination_ip", "DestinationIPInput"},
      {"destination_port", "DestinationPortInput"},
      {"source_ip", "SourceIPInput"},
      {"source_port", "SourcePortInput"},
      {"direct_source_ip", "DirectSourceIPInput"},
  };
  for (const auto& [name, type] : inputs) {
    for (const std::string field : {"matcher", "shadow_matcher"}) {
      SCOPED_TRACE(absl::StrCat(field, " ", name));
      create(load(absl::StrCat(
          "stat_prefix: test\n", field, ":",
          matcherWithInput(
              absl::StrCat("envoy.matching.inputs.", name),
              absl::StrCat("envoy.extensions.matching.common_inputs.network.v3.", type)))));
    }
  }

  create(load(absl::StrCat(
      "stat_prefix: test\nmatcher:",
      matcherWithInput("envoy.matching.inputs.filter_state",
                       "envoy.extensions.matching.common_inputs.network.v3.FilterStateInput",
                       "              key: k"))));
}

// Matcher inputs that a UDP session does not have are rejected in matcher and shadow_matcher.
TEST_F(RbacConfigTest, DisallowedMatcherInputsRejected) {
  const std::vector<std::tuple<std::string, std::string, std::string>> inputs = {
      {"envoy.matching.inputs.server_name",
       "envoy.extensions.matching.common_inputs.network.v3.ServerNameInput", ""},
      {"envoy.matching.inputs.request_header", "envoy.type.matcher.v3.HttpRequestHeaderMatchInput",
       "              header_name: x-test"},
  };
  for (const auto& [name, type, input_config] : inputs) {
    for (const std::string field : {"matcher", "shadow_matcher"}) {
      SCOPED_TRACE(absl::StrCat(field, " ", name));
      EXPECT_THROW_WITH_REGEX(
          create(load(absl::StrCat("stat_prefix: test\n", field, ":",
                                   matcherWithInput(name, type, input_config)))),
          EnvoyException, "UDP session RBAC filter cannot match");
    }
  }
}

// An empty stat_prefix fails validation.
TEST_F(RbacConfigTest, EmptyStatPrefixRejected) {
  EXPECT_THROW_WITH_REGEX(create(load("shadow_rules_stat_prefix: x")), EnvoyException,
                          "StatPrefix");
}

} // namespace
} // namespace RBACFilter
} // namespace SessionFilters
} // namespace UdpProxy
} // namespace UdpFilters
} // namespace Extensions
} // namespace Envoy
