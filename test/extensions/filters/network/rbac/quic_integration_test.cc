#include "test/integration/http_integration.h"
#include "test/integration/quic_http_integration_test.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace RBACFilter {
namespace {

using testing::Eq;

class RoleBasedAccessControlNetworkFilterQuicIntegrationTest
    : public Envoy::Quic::QuicHttpIntegrationTest {
public:
  // Adds an RBAC network filter in front of HCM with the given rules and shadow rules.
  void addRbacFilter(const std::string& rules, const std::string& shadow_rules = "") {
    config_helper_.addNetworkFilter(fmt::format(R"EOF(
name: rbac
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.network.rbac.v3.RBAC
  stat_prefix: quic.
{}{}
)EOF",
                                                rules, shadow_rules));
  }

  // A DENY policy matching the loopback source address the test client connects from.
  std::string denyLoopbackRules() const {
    return fmt::format(R"EOF(
  rules:
    action: DENY
    policies:
      "deny_loopback":
        permissions:
          - any: true
        principals:
          - direct_remote_ip:
              address_prefix: "{}"
              prefix_len: {}
)EOF",
                       Network::Test::getLoopbackAddressString(version_),
                       version_ == Network::Address::IpVersion::v4 ? 8 : 128);
  }

  static constexpr absl::string_view AllowAllRules = R"EOF(
  rules:
    policies:
      "allow_all":
        permissions:
          - any: true
        principals:
          - any: true
)EOF";

  static constexpr absl::string_view ShadowDenyAllRules = R"EOF(
  shadow_rules:
    policies:
      "deny_all":
        permissions:
          - any: true
        principals:
          - not_id:
              any: true
)EOF";

  void enableRuntimeGuard(bool enabled) {
    BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
        lookupPort("admin"), "POST",
        fmt::format("/runtime_modify?envoy.reloadable_features.network_rbac_enforce_on_quic={}",
                    enabled ? "true" : "false"),
        "", Http::CodecType::HTTP1, version_);
    ASSERT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, RoleBasedAccessControlNetworkFilterQuicIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// A connection from a denied source address is closed when the handshake completes, before any
// request reaches HCM.
TEST_P(RoleBasedAccessControlNetworkFilterQuicIntegrationTest, DeniedSourceIp) {
  addRbacFilter(denyLoopbackRules());
  initialize();

  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_FALSE(response->complete());

  test_server_->waitForCounter("quic.rbac.denied", Eq(1));
  EXPECT_EQ(0U, test_server_->counter("quic.rbac.allowed")->value());
  EXPECT_EQ(0U, test_server_->counter("http.config_test.downstream_rq_total")->value());
}

TEST_P(RoleBasedAccessControlNetworkFilterQuicIntegrationTest, AllowedWithShadowDeny) {
  addRbacFilter(std::string(AllowAllRules), std::string(ShadowDenyAllRules));
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->close();

  EXPECT_EQ(1U, test_server_->counter("quic.rbac.allowed")->value());
  EXPECT_EQ(0U, test_server_->counter("quic.rbac.denied")->value());
  EXPECT_EQ(1U, test_server_->counter("quic.rbac.shadow_denied")->value());
  EXPECT_EQ(0U, test_server_->counter("quic.rbac.shadow_allowed")->value());
}

// With the runtime guard off, QUIC connections are not checked.
TEST_P(RoleBasedAccessControlNetworkFilterQuicIntegrationTest, RuntimeGuardDisabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.network_rbac_enforce_on_quic",
                                    "false");
  addRbacFilter(denyLoopbackRules());
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->close();

  EXPECT_EQ(0U, test_server_->counter("quic.rbac.denied")->value());
}

// A resumed connection sending early data is denied before its first early request reaches HCM.
TEST_P(RoleBasedAccessControlNetworkFilterQuicIntegrationTest, DeniedEarlyData) {
  // Make sure both connections use the same session cache.
  concurrency_ = 1;
  config_helper_.addRuntimeOverride("envoy.reloadable_features.network_rbac_enforce_on_quic",
                                    "false");
  addRbacFilter(denyLoopbackRules());
  initialize();

  // The first connection is not checked, and gets a session ticket.
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response1 =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response1->headers().getStatusValue());
  codec_client_->close();
  test_server_->waitForCounter("http.config_test.downstream_rq_total", Eq(1));

  enableRuntimeGuard(true);

  // The second connection sends its request as early data.
  codec_client_ = makeRawHttp3Connection(makeClientConnection(lookupPort("http")), std::nullopt,
                                         /*wait_for_1rtt_key=*/false);
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_FALSE(response2->complete());

  test_server_->waitForCounter("quic.rbac.denied", Eq(1));
  EXPECT_EQ(1U, test_server_->counter("http.config_test.downstream_rq_total")->value());
}

} // namespace
} // namespace RBACFilter
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
