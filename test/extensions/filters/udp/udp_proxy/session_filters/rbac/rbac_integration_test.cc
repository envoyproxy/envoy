#include <string>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/extensions/filters/udp/udp_proxy/session/rbac/v3/rbac.pb.h"
#include "envoy/extensions/filters/udp/udp_proxy/v3/udp_proxy.pb.h"

#include "test/extensions/filters/udp/udp_proxy/session_filters/psc_setter.h"
#include "test/extensions/filters/udp/udp_proxy/session_filters/psc_setter.pb.h"
#include "test/integration/integration.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"

using testing::Eq;

namespace Envoy {
namespace Extensions {
namespace UdpFilters {
namespace UdpProxy {
namespace SessionFilters {
namespace RBACFilter {
namespace {

class RbacUdpIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                               public BaseIntegrationTest {
public:
  RbacUdpIntegrationTest()
      : BaseIntegrationTest(GetParam(), ConfigHelper::baseUdpListenerConfig()) {
    skip_tag_extraction_rule_check_ = true;
  }

  std::string clientPrefix() const {
    return version_ == Network::Address::IpVersion::v4
               ? "{address_prefix: 127.0.0.1, prefix_len: 32}"
               : "{address_prefix: '::1', prefix_len: 128}";
  }

  std::string otherPrefix() const {
    return version_ == Network::Address::IpVersion::v4
               ? "{address_prefix: 192.0.2.0, prefix_len: 24}"
               : "{address_prefix: '2001:db8::', prefix_len: 32}";
  }

  // ALLOW rules that admit only the sender with the given CIDR.
  std::string rules(const std::string& field, const std::string& cidr) const {
    return fmt::format(R"EOF(
      {}:
        action: ALLOW
        policies:
          test-client:
            permissions:
            - any: true
            principals:
            - remote_ip: {}
)EOF",
                       field, cidr);
  }

  // Starts Envoy with the RBAC session filter, optionally followed by another session filter.
  void initializeFilter(const std::string& rbac_body, bool with_cluster_setter = false) {
    setUdpFakeUpstream(FakeUpstreamConfig::UdpConfig());

    std::string yaml = fmt::format(R"EOF(
name: udp_proxy
typed_config:
  '@type': type.googleapis.com/envoy.extensions.filters.udp.udp_proxy.v3.UdpProxyConfig
  stat_prefix: rbac_test
  matcher:
    on_no_match:
      action:
        name: route
        typed_config:
          '@type': type.googleapis.com/envoy.extensions.filters.udp.udp_proxy.v3.Route
          cluster: cluster_0
  session_filters:
  - name: envoy.filters.udp.session.rbac
    typed_config:
      '@type': type.googleapis.com/envoy.extensions.filters.udp.udp_proxy.session.rbac.v3.RBAC
      stat_prefix: rbac_test
{}
)EOF",
                                   rbac_body);
    if (with_cluster_setter) {
      absl::StrAppend(&yaml, R"EOF(
  - name: test.udp_session.psc_setter
    typed_config:
      '@type': type.googleapis.com/test.extensions.filters.udp.udp_proxy.session_filters.PerSessionClusterSetterFilterConfig
      cluster: cluster_0
)EOF");
    }
    config_helper_.addListenerFilter(yaml);
    BaseIntegrationTest::initialize();
  }

  // Returns the full name of the counter registered under the listener scope.
  std::string rbacCounter(const std::string& name) {
    const std::string suffix = absl::StrCat("rbac_test.rbac.", name);
    for (const auto& counter : test_server_->counters()) {
      if (absl::EndsWith(counter->name(), suffix)) {
        return counter->name();
      }
    }
    ADD_FAILURE() << "no counter ends with " << suffix;
    return suffix;
  }

  Network::Address::InstanceConstSharedPtr listenerAddress() {
    return *Network::Utility::resolveUrl(
        fmt::format("udp://{}:{}", Network::Test::getLoopbackAddressUrlString(version_),
                    lookupPort("listener_0")));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, RbacUdpIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// An allowed sender's datagram reaches the upstream and the reply comes back.
TEST_P(RbacUdpIntegrationTest, AllowedSenderRoundTrip) {
  initializeFilter(rules("rules", clientPrefix()));
  Network::Test::UdpSyncPeer client(version_);
  client.write("hello", *listenerAddress());

  Network::UdpRecvData request_datagram;
  ASSERT_TRUE(fake_upstreams_[0]->waitForUdpDatagram(request_datagram));
  EXPECT_EQ("hello", request_datagram.buffer_->toString());

  fake_upstreams_[0]->sendUdpDatagram("world", request_datagram.addresses_.peer_);
  Network::UdpRecvData response_datagram;
  client.recv(response_datagram);
  EXPECT_EQ("world", response_datagram.buffer_->toString());

  test_server_->waitForCounter(rbacCounter("allowed"), Eq(1));
  EXPECT_EQ(0, test_server_->counter(rbacCounter("denied"))->value());
}

// A denied sender's datagrams never reach the upstream.
TEST_P(RbacUdpIntegrationTest, DeniedSenderDropped) {
  initializeFilter(rules("rules", otherPrefix()));
  Network::Test::UdpSyncPeer client(version_);
  client.write("hello", *listenerAddress());
  test_server_->waitForCounter(rbacCounter("denied"), Eq(1));

  client.write("again", *listenerAddress());
  test_server_->waitForCounter("udp.rbac_test.downstream_sess_rx_datagrams", Eq(2));

  Network::UdpRecvData request_datagram;
  EXPECT_FALSE(
      fake_upstreams_[0]->waitForUdpDatagram(request_datagram, std::chrono::milliseconds(500)));
  EXPECT_EQ(1, test_server_->counter(rbacCounter("denied"))->value());
  EXPECT_EQ(0, test_server_->counter(rbacCounter("allowed"))->value());
}

// A denied session stays active in the proxy until the proxy's idle timeout.
TEST_P(RbacUdpIntegrationTest, DeniedSessionStaysActive) {
  initializeFilter(rules("rules", otherPrefix()));
  Network::Test::UdpSyncPeer client(version_);
  client.write("hello", *listenerAddress());

  test_server_->waitForCounter(rbacCounter("denied"), Eq(1));
  test_server_->waitForGauge("udp.rbac_test.downstream_sess_active", Eq(1));
  EXPECT_EQ(0, test_server_->counter("udp.rbac_test.idle_timeout")->value());
}

// Shadow rules that deny are only counted and the datagram still reaches the upstream.
TEST_P(RbacUdpIntegrationTest, ShadowDenyDoesNotBlock) {
  initializeFilter(
      absl::StrCat(rules("rules", clientPrefix()), rules("shadow_rules", otherPrefix())));
  Network::Test::UdpSyncPeer client(version_);
  client.write("hello", *listenerAddress());

  Network::UdpRecvData request_datagram;
  ASSERT_TRUE(fake_upstreams_[0]->waitForUdpDatagram(request_datagram));
  EXPECT_EQ("hello", request_datagram.buffer_->toString());

  test_server_->waitForCounter(rbacCounter("allowed"), Eq(1));
  test_server_->waitForCounter(rbacCounter("shadow_denied"), Eq(1));
  EXPECT_EQ(0, test_server_->counter(rbacCounter("denied"))->value());
}

// An allowed session passes through the next session filter to the upstream.
TEST_P(RbacUdpIntegrationTest, ChainedWithAnotherSessionFilterAllowed) {
  initializeFilter(rules("rules", clientPrefix()), /*with_cluster_setter=*/true);
  Network::Test::UdpSyncPeer client(version_);
  client.write("hello", *listenerAddress());

  Network::UdpRecvData request_datagram;
  ASSERT_TRUE(fake_upstreams_[0]->waitForUdpDatagram(request_datagram));
  EXPECT_EQ("hello", request_datagram.buffer_->toString());

  fake_upstreams_[0]->sendUdpDatagram("world", request_datagram.addresses_.peer_);
  Network::UdpRecvData response_datagram;
  client.recv(response_datagram);
  EXPECT_EQ("world", response_datagram.buffer_->toString());
  test_server_->waitForCounter(rbacCounter("allowed"), Eq(1));
}

// A denied session stops the chain before the next session filter and reaches no upstream.
TEST_P(RbacUdpIntegrationTest, ChainedWithAnotherSessionFilterDenied) {
  initializeFilter(rules("rules", otherPrefix()), /*with_cluster_setter=*/true);
  Network::Test::UdpSyncPeer client(version_);
  client.write("hello", *listenerAddress());

  test_server_->waitForCounter(rbacCounter("denied"), Eq(1));
  Network::UdpRecvData request_datagram;
  EXPECT_FALSE(
      fake_upstreams_[0]->waitForUdpDatagram(request_datagram, std::chrono::milliseconds(500)));
}

} // namespace
} // namespace RBACFilter
} // namespace SessionFilters
} // namespace UdpProxy
} // namespace UdpFilters
} // namespace Extensions
} // namespace Envoy
