#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "envoy/config/rbac/v3/rbac.pb.h"
#include "envoy/extensions/filters/udp/udp_proxy/session/rbac/v3/rbac.pb.h"

#include "source/common/network/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/filters/common/rbac/utility.h"
#include "source/extensions/filters/udp/udp_proxy/session_filters/rbac/rbac_filter.h"

#include "test/extensions/filters/udp/udp_proxy/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;
using testing::Optional;

namespace Envoy {
namespace Extensions {
namespace UdpFilters {
namespace UdpProxy {
namespace SessionFilters {
namespace RBACFilter {
namespace {

constexpr absl::string_view kFilterNamespace = "envoy.filters.udp.session.rbac";

class RbacFilterTest : public testing::Test {
public:
  // Builds the filter from a YAML fragment that is merged into a config with stat_prefix "dns".
  void setup(const std::string& yaml) {
    RbacConfig proto_config;
    TestUtility::loadFromYaml("stat_prefix: dns\n" + yaml, proto_config);
    config_ = std::make_shared<RoleBasedAccessControlFilterConfig>(
        proto_config, *store_.rootScope(), context_, ProtobufMessage::getStrictValidationVisitor());
    filter_ = std::make_unique<RoleBasedAccessControlFilter>(config_);
    filter_->initializeReadFilterCallbacks(callbacks_);
  }

  void setRemoteAddress(const std::string& ip, uint32_t port = 5000) {
    callbacks_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
        Network::Utility::parseInternetAddressNoThrow(ip, port));
  }

  void setLocalAddress(const std::string& ip, uint32_t port) {
    callbacks_.stream_info_.downstream_connection_info_provider_->setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow(ip, port));
  }

  uint64_t counterValue(const std::string& name) {
    const auto counter = TestUtility::findCounter(store_, name);
    return counter == nullptr ? 0 : counter->value();
  }

  const Protobuf::Struct* filterMetadata() {
    const auto& metadata = callbacks_.stream_info_.dynamicMetadata().filter_metadata();
    const auto it = metadata.find(std::string(kFilterNamespace));
    return it == metadata.end() ? nullptr : &it->second;
  }

  const std::optional<std::string>& terminationDetails() {
    return callbacks_.stream_info_.connectionTerminationDetails();
  }

  void expectDeniedBy(const std::string& policy) {
    EXPECT_THAT(terminationDetails(),
                Optional(absl::StrCat("rbac_access_denied_matched_policy[", policy, "]")));
  }

  Network::UdpRecvData data_;
  Stats::IsolatedStoreImpl store_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<MockReadFilterCallbacks> callbacks_;
  RoleBasedAccessControlFilterConfigSharedPtr config_;
  std::unique_ptr<RoleBasedAccessControlFilter> filter_;
};

constexpr absl::string_view kAllowIpv4Rules = R"EOF(
rules:
  action: ALLOW
  policies:
    internal:
      permissions:
      - any: true
      principals:
      - remote_ip:
          address_prefix: 10.0.0.0
          prefix_len: 24
)EOF";

// A session from an address in the allowed IPv4 CIDR continues the chain.
TEST_F(RbacFilterTest, AllowsIpv4InsideCidr) {
  setup(std::string(kAllowIpv4Rules));
  setRemoteAddress("10.0.0.7");

  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().allowed_.value());
  EXPECT_EQ(0U, config_->stats().denied_.value());
  EXPECT_FALSE(terminationDetails().has_value());
}

// A session from an address outside the allowed IPv4 CIDR is stopped.
TEST_F(RbacFilterTest, DeniesIpv4OutsideCidr) {
  setup(std::string(kAllowIpv4Rules));
  setRemoteAddress("192.0.2.1");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  EXPECT_EQ(0U, config_->stats().allowed_.value());
  EXPECT_EQ(1U, config_->stats().denied_.value());
}

// The first and last addresses of the CIDR are allowed and the neighbors are denied.
TEST_F(RbacFilterTest, CidrBoundary) {
  const std::vector<std::pair<std::string, ReadFilterStatus>> cases = {
      {"10.0.0.0", ReadFilterStatus::Continue},
      {"10.0.0.255", ReadFilterStatus::Continue},
      {"9.255.255.255", ReadFilterStatus::StopIteration},
      {"10.0.1.0", ReadFilterStatus::StopIteration},
  };
  for (const auto& [ip, expected] : cases) {
    SCOPED_TRACE(ip);
    setup(std::string(kAllowIpv4Rules));
    setRemoteAddress(ip);
    EXPECT_EQ(expected, filter_->onNewSession());
  }
}

constexpr absl::string_view kAllowIpv6Rules = R"EOF(
rules:
  action: ALLOW
  policies:
    internal:
      permissions:
      - any: true
      principals:
      - remote_ip:
          address_prefix: '2001:db8::'
          prefix_len: 32
)EOF";

// A session from an address in the allowed IPv6 CIDR continues the chain.
TEST_F(RbacFilterTest, AllowsIpv6InsideCidr) {
  setup(std::string(kAllowIpv6Rules));
  setRemoteAddress("2001:db8:ffff::1");

  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().allowed_.value());
}

// A session from an address outside the allowed IPv6 CIDR is stopped.
TEST_F(RbacFilterTest, DeniesIpv6OutsideCidr) {
  setup(std::string(kAllowIpv6Rules));
  setRemoteAddress("2001:db9::1");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().denied_.value());
}

// An IPv4 sender never matches an IPv6 CIDR.
TEST_F(RbacFilterTest, Ipv4SenderDoesNotMatchIpv6Cidr) {
  setup(std::string(kAllowIpv6Rules));
  setRemoteAddress("10.0.0.7");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
}

// A matching policy of a DENY rule is named in the termination details.
TEST_F(RbacFilterTest, DenyActionMatchNamesPolicy) {
  setup(R"EOF(
rules:
  action: DENY
  policies:
    block-bad:
      permissions:
      - any: true
      principals:
      - remote_ip:
          address_prefix: 10.0.0.0
          prefix_len: 8
)EOF");
  setRemoteAddress("10.1.2.3");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  expectDeniedBy("block-bad");
  EXPECT_EQ(1U, config_->stats().denied_.value());
}

// A DENY rule that matches nothing allows the session.
TEST_F(RbacFilterTest, DenyActionMissAllows) {
  setup(R"EOF(
rules:
  action: DENY
  policies:
    block-bad:
      permissions:
      - any: true
      principals:
      - remote_ip:
          address_prefix: 10.0.0.0
          prefix_len: 8
)EOF");
  setRemoteAddress("192.0.2.1");

  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_FALSE(terminationDetails().has_value());
}

// An ALLOW rule that matches nothing reports no policy in the termination details.
TEST_F(RbacFilterTest, AllowActionMissReportsNoPolicy) {
  setup(std::string(kAllowIpv4Rules));
  setRemoteAddress("192.0.2.1");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  expectDeniedBy("none");
}

// Whitespace in the policy name is replaced in the termination details.
TEST_F(RbacFilterTest, PolicyNameWhitespaceIsSanitized) {
  setup(R"EOF(
rules:
  action: DENY
  policies:
    "block bad":
      permissions:
      - any: true
      principals:
      - any: true
)EOF");
  setRemoteAddress("10.1.2.3");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  expectDeniedBy("block_bad");
}

// Datagrams of an allowed session continue the chain.
TEST_F(RbacFilterTest, OnDataAfterAllowContinues) {
  setup(std::string(kAllowIpv4Rules));
  setRemoteAddress("10.0.0.7");

  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onData(data_));
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onData(data_));
  EXPECT_EQ(1U, config_->stats().allowed_.value());
}

// Datagrams of a denied session are stopped and not counted again.
TEST_F(RbacFilterTest, OnDataAfterDenyStops) {
  setup(std::string(kAllowIpv4Rules));
  setRemoteAddress("192.0.2.1");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onData(data_));
  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onData(data_));
  EXPECT_EQ(1U, config_->stats().denied_.value());
}

// Without rules the session is allowed and nothing is counted or recorded.
TEST_F(RbacFilterTest, NoRulesAllowsWithoutStats) {
  setup("");
  setRemoteAddress("192.0.2.1");

  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onData(data_));
  EXPECT_EQ(0U, config_->stats().allowed_.value());
  EXPECT_EQ(0U, config_->stats().denied_.value());
  EXPECT_EQ(0U, config_->stats().shadow_allowed_.value());
  EXPECT_EQ(0U, config_->stats().shadow_denied_.value());
  EXPECT_EQ(nullptr, filterMetadata());
  EXPECT_FALSE(terminationDetails().has_value());
}

// The stat names are "<stat_prefix>.rbac.<name>" and the registered counters carry the counts.
TEST_F(RbacFilterTest, StatNames) {
  setup(std::string(kAllowIpv4Rules));

  EXPECT_EQ("dns.rbac.allowed", config_->stats().allowed_.name());
  EXPECT_EQ("dns.rbac.denied", config_->stats().denied_.name());
  EXPECT_EQ("dns.rbac.shadow_allowed", config_->stats().shadow_allowed_.name());
  EXPECT_EQ("dns.rbac.shadow_denied", config_->stats().shadow_denied_.name());

  setRemoteAddress("10.0.0.7");
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, counterValue("dns.rbac.allowed"));
  EXPECT_EQ(0U, counterValue("dns.rbac.denied"));

  setRemoteAddress("192.0.2.1");
  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  EXPECT_EQ(1U, counterValue("dns.rbac.allowed"));
  EXPECT_EQ(1U, counterValue("dns.rbac.denied"));
}

constexpr absl::string_view kShadowRules = R"EOF(
shadow_rules:
  action: ALLOW
  policies:
    shadow-internal:
      permissions:
      - any: true
      principals:
      - remote_ip:
          address_prefix: 10.0.0.0
          prefix_len: 24
)EOF";

// A shadow deny is recorded in stats and metadata and does not block the session.
TEST_F(RbacFilterTest, ShadowDenyDoesNotBlock) {
  setup(std::string(kShadowRules) + R"EOF(
rules:
  action: ALLOW
  policies:
    everyone:
      permissions:
      - any: true
      principals:
      - any: true
)EOF");
  setRemoteAddress("192.0.2.1");

  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onData(data_));
  EXPECT_EQ(1U, config_->stats().allowed_.value());
  EXPECT_EQ(0U, config_->stats().denied_.value());
  EXPECT_EQ(0U, config_->stats().shadow_allowed_.value());
  EXPECT_EQ(1U, config_->stats().shadow_denied_.value());

  const auto* metadata = filterMetadata();
  ASSERT_NE(nullptr, metadata);
  const auto& keys = Filters::Common::RBAC::DynamicMetadataKeysSingleton::get();
  EXPECT_EQ(keys.EngineResultDenied,
            metadata->fields().at(keys.ShadowEngineResultField).string_value());
  EXPECT_EQ(0U, metadata->fields().count(keys.ShadowEffectivePolicyIdField));
  EXPECT_FALSE(terminationDetails().has_value());
}

// A shadow allow records the matched policy in the metadata.
TEST_F(RbacFilterTest, ShadowAllowRecordsPolicy) {
  setup(std::string(kShadowRules));
  setRemoteAddress("10.0.0.7");

  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().shadow_allowed_.value());
  EXPECT_EQ(0U, config_->stats().shadow_denied_.value());
  EXPECT_EQ(0U, config_->stats().allowed_.value());
  EXPECT_EQ(0U, config_->stats().denied_.value());

  const auto* metadata = filterMetadata();
  ASSERT_NE(nullptr, metadata);
  const auto& keys = Filters::Common::RBAC::DynamicMetadataKeysSingleton::get();
  EXPECT_EQ(keys.EngineResultAllowed,
            metadata->fields().at(keys.ShadowEngineResultField).string_value());
  EXPECT_EQ("shadow-internal",
            metadata->fields().at(keys.ShadowEffectivePolicyIdField).string_value());
}

// A denied session is counted by both the enforced and the shadow engine.
TEST_F(RbacFilterTest, ShadowAndEnforcedBothEvaluated) {
  setup(std::string(kShadowRules) + std::string(kAllowIpv4Rules));
  setRemoteAddress("192.0.2.1");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().denied_.value());
  EXPECT_EQ(1U, config_->stats().shadow_denied_.value());
  EXPECT_NE(nullptr, filterMetadata());
}

// The shadow stat prefix is part of the shadow stat names and the metadata keys.
TEST_F(RbacFilterTest, ShadowRulesStatPrefix) {
  setup("shadow_rules_stat_prefix: sh_\n" + std::string(kShadowRules));
  setRemoteAddress("10.0.0.7");

  EXPECT_EQ("dns.rbac.sh_.shadow_allowed", config_->stats().shadow_allowed_.name());
  EXPECT_EQ("dns.rbac.sh_.shadow_denied", config_->stats().shadow_denied_.name());

  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, counterValue("dns.rbac.sh_.shadow_allowed"));

  const auto* metadata = filterMetadata();
  ASSERT_NE(nullptr, metadata);
  EXPECT_EQ("allowed", metadata->fields().at("sh_shadow_engine_result").string_value());
  EXPECT_EQ("shadow-internal",
            metadata->fields().at("sh_shadow_effective_policy_id").string_value());
}

std::string sourceIpMatcher(const std::string& field, const std::string& action,
                            const std::string& on_no_match = "") {
  return fmt::format(R"EOF(
{}:
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: envoy.matching.inputs.source_ip
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.matching.common_inputs.network.v3.SourceIPInput
          value_match:
            exact: 10.0.0.7
      on_match:
        action:
          name: action
          typed_config:
            "@type": type.googleapis.com/envoy.config.rbac.v3.Action
            name: matched-seven
            action: {}
{}
)EOF",
                     field, action, on_no_match);
}

// A shadow_matcher is evaluated like shadow_rules.
TEST_F(RbacFilterTest, ShadowMatcher) {
  setup(sourceIpMatcher("shadow_matcher", "ALLOW"));

  setRemoteAddress("10.0.0.7");
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().shadow_allowed_.value());

  setRemoteAddress("10.0.0.8");
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().shadow_denied_.value());
}

// The principals of one policy are combined with and, or and not.
TEST_F(RbacFilterTest, AndOrNotPrincipals) {
  setup(R"EOF(
rules:
  action: ALLOW
  policies:
    combined:
      permissions:
      - any: true
      principals:
      - and_ids:
          ids:
          - or_ids:
              ids:
              - remote_ip: {address_prefix: 10.0.0.0, prefix_len: 24}
              - remote_ip: {address_prefix: 10.0.1.0, prefix_len: 24}
          - not_id:
              remote_ip: {address_prefix: 10.0.1.5, prefix_len: 32}
)EOF");

  const std::vector<std::pair<std::string, ReadFilterStatus>> cases = {
      {"10.0.0.9", ReadFilterStatus::Continue},
      {"10.0.1.9", ReadFilterStatus::Continue},
      {"10.0.1.5", ReadFilterStatus::StopIteration},
      {"10.0.2.9", ReadFilterStatus::StopIteration},
  };
  for (const auto& [ip, expected] : cases) {
    SCOPED_TRACE(ip);
    setRemoteAddress(ip);
    EXPECT_EQ(expected, filter_->onNewSession());
  }
}

// The permissions of one policy are combined with and, or and not.
TEST_F(RbacFilterTest, AndOrNotPermissions) {
  setup(R"EOF(
rules:
  action: ALLOW
  policies:
    ports:
      permissions:
      - and_rules:
          rules:
          - or_rules:
              rules:
              - destination_port: 53
              - destination_port: 5353
          - not_rule:
              destination_ip: {address_prefix: 192.0.2.0, prefix_len: 24}
      principals:
      - any: true
)EOF");

  const std::vector<std::tuple<std::string, uint32_t, ReadFilterStatus>> cases = {
      {"10.0.0.1", 53, ReadFilterStatus::Continue},
      {"10.0.0.1", 5353, ReadFilterStatus::Continue},
      {"10.0.0.1", 80, ReadFilterStatus::StopIteration},
      {"192.0.2.9", 53, ReadFilterStatus::StopIteration},
  };
  for (const auto& [ip, port, expected] : cases) {
    SCOPED_TRACE(absl::StrCat(ip, ":", port));
    setLocalAddress(ip, port);
    EXPECT_EQ(expected, filter_->onNewSession());
  }
}

// destination_port matches the local port of the session.
TEST_F(RbacFilterTest, DestinationPort) {
  setup(R"EOF(
rules:
  action: ALLOW
  policies:
    dns:
      permissions:
      - destination_port: 53
      principals:
      - any: true
)EOF");

  setLocalAddress("10.0.0.1", 53);
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());

  setLocalAddress("10.0.0.1", 54);
  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  expectDeniedBy("none");
}

// A filter_state principal matches the string object of the session.
TEST_F(RbacFilterTest, FilterStatePrincipal) {
  setup(R"EOF(
rules:
  action: ALLOW
  policies:
    tagged:
      permissions:
      - any: true
      principals:
      - filter_state:
          key: test.tenant
          string_match:
            exact: blue
)EOF");

  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());

  callbacks_.stream_info_.filter_state_->setData(
      "test.tenant", std::make_shared<::Envoy::Router::StringAccessorImpl>("blue"));
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().allowed_.value());
  EXPECT_EQ(1U, config_->stats().denied_.value());
}

// A matcher with an ALLOW action allows the matching source IP and denies the rest.
TEST_F(RbacFilterTest, MatcherAllow) {
  setup(sourceIpMatcher("matcher", "ALLOW"));

  setRemoteAddress("10.0.0.7");
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().allowed_.value());

  setRemoteAddress("10.0.0.8");
  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().denied_.value());
  expectDeniedBy("none");
}

// A matcher with a DENY action denies the matching source IP and names the action.
TEST_F(RbacFilterTest, MatcherDeny) {
  setup(sourceIpMatcher("matcher", "DENY", R"EOF(
  on_no_match:
    action:
      name: action
      typed_config:
        "@type": type.googleapis.com/envoy.config.rbac.v3.Action
        name: fallback
        action: ALLOW
)EOF"));

  setRemoteAddress("10.0.0.7");
  EXPECT_EQ(ReadFilterStatus::StopIteration, filter_->onNewSession());
  expectDeniedBy("matched-seven");
  EXPECT_EQ(1U, config_->stats().denied_.value());

  setRemoteAddress("10.0.0.8");
  EXPECT_EQ(ReadFilterStatus::Continue, filter_->onNewSession());
  EXPECT_EQ(1U, config_->stats().allowed_.value());
}

} // namespace
} // namespace RBACFilter
} // namespace SessionFilters
} // namespace UdpProxy
} // namespace UdpFilters
} // namespace Extensions
} // namespace Envoy
