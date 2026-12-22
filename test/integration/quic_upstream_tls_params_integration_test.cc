#include <functional>
#include <string>
#include <vector>

#include "envoy/extensions/transport_sockets/tls/v3/common.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls.pb.h"

#include "test/integration/http_protocol_integration.h"

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

using envoy::extensions::transport_sockets::tls::v3::TlsParameters;
using envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext;
using testing::AnyOf;
using testing::ElementsAre;

// The TLS settings of a cluster take effect on upstream HTTP/3 connections as they do on TLS over
// TCP, so each test runs with both transports and expects the same result.
class UpstreamTlsParamsIntegrationTest : public HttpProtocolIntegrationTest {
public:
  void initializeWith(std::function<void(UpstreamTlsContext&)> configure) {
    upstream_tls_ = true;
    config_helper_.configureUpstreamTls(
        /*use_alpn=*/false, /*http3=*/upstreamProtocol() == Http::CodecType::HTTP3,
        /*alternate_protocol_cache_config=*/{}, configure);
    HttpProtocolIntegrationTest::initialize();
    codec_client_ = makeHttpConnection(lookupPort("http"));
  }

  void initializeWithTlsParams(std::function<void(TlsParameters&)> configure) {
    initializeWith([configure](UpstreamTlsContext& tls_context) {
      configure(*tls_context.mutable_common_tls_context()->mutable_tls_params());
    });
  }

  void sendRequestAndExpectResponse() {
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  // Returns the response status if the cluster only allows `algorithm`.
  std::string statusWithSignatureAlgorithm(const std::string& algorithm) {
    // Unlike other fake upstreams, this one handshakes without the test waiting for a connection.
    autonomous_upstream_ = true;
    initializeWithTlsParams(
        [&algorithm](TlsParameters& params) { params.add_signature_algorithms(algorithm); });
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    EXPECT_TRUE(response->waitForEndStream());
    // A rejected handshake fails the connection immediately.
    EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_connect_timeout")->value());
    return std::string(response->headers().getStatusValue());
  }

  // Names of the values which the cluster's TLS handshakes negotiated, for `curves`, `sigalgs` or
  // `ciphers`.
  std::vector<std::string> negotiated(absl::string_view kind) {
    const std::string prefix = absl::StrCat("cluster.cluster_0.ssl.", kind, ".");
    std::vector<std::string> names;
    for (const auto& counter : test_server_->counters()) {
      if (counter->value() > 0 && absl::StartsWith(counter->name(), prefix)) {
        names.push_back(counter->name().substr(prefix.size()));
      }
    }
    return names;
  }

  // Sends a request, closes the upstream connection and sends another request, which has to use a
  // new connection.
  void sendRequestsOnTwoUpstreamConnections() {
    sendRequestAndExpectResponse();
    ASSERT_TRUE(fake_upstream_connection_->close());
    ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
    fake_upstream_connection_.reset();
    test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", testing::Ge(1));
    sendRequestAndExpectResponse();
    test_server_->waitForCounter("cluster.cluster_0.ssl.handshake", testing::Eq(2));
  }
};

INSTANTIATE_TEST_SUITE_P(Protocols, UpstreamTlsParamsIntegrationTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams(
                             {Http::CodecType::HTTP1},
                             {Http::CodecType::HTTP2, Http::CodecType::HTTP3})),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(UpstreamTlsParamsIntegrationTest, Defaults) {
  initializeWithTlsParams([](TlsParameters&) {});
  sendRequestAndExpectResponse();
  EXPECT_THAT(negotiated("curves"), ElementsAre("X25519MLKEM768"));
  EXPECT_THAT(negotiated("sigalgs"), ElementsAre("rsa_pss_rsae_sha256"));
}

TEST_P(UpstreamTlsParamsIntegrationTest, EcdhCurves) {
  initializeWithTlsParams([](TlsParameters& params) { params.add_ecdh_curves("P-384"); });
  sendRequestAndExpectResponse();
  EXPECT_THAT(negotiated("curves"), ElementsAre("P-384"));
}

// The upstream has an RSA certificate, so it can sign with the first algorithm only.
TEST_P(UpstreamTlsParamsIntegrationTest, SignatureAlgorithmsAcceptUpstream) {
  EXPECT_EQ("200", statusWithSignatureAlgorithm("rsa_pss_rsae_sha256"));
}

TEST_P(UpstreamTlsParamsIntegrationTest, SignatureAlgorithmsRejectUpstream) {
  EXPECT_EQ("503", statusWithSignatureAlgorithm("ecdsa_secp256r1_sha256"));
  EXPECT_THAT(negotiated("sigalgs"), ElementsAre());
}

TEST_P(UpstreamTlsParamsIntegrationTest, CompliancePolicy) {
  initializeWithTlsParams(
      [](TlsParameters& params) { params.add_compliance_policies(TlsParameters::FIPS_202205); });
  sendRequestAndExpectResponse();
  EXPECT_THAT(negotiated("curves"), ElementsAre(AnyOf("P-256", "P-384")));
  EXPECT_THAT(negotiated("ciphers"),
              ElementsAre(AnyOf("TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384")));
}

// With the runtime guard off, only TLS over TCP applies the settings.
TEST_P(UpstreamTlsParamsIntegrationTest, RuntimeGuardOff) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_upstream_apply_tls_settings",
                                    "false");
  initializeWith([](UpstreamTlsContext& tls_context) {
    tls_context.mutable_max_session_keys()->set_value(0);
    tls_context.mutable_common_tls_context()->mutable_tls_params()->add_ecdh_curves("P-384");
  });
  sendRequestsOnTwoUpstreamConnections();
  const bool http3 = upstreamProtocol() == Http::CodecType::HTTP3;
  EXPECT_THAT(negotiated("curves"), ElementsAre(http3 ? "X25519MLKEM768" : "P-384"));
  EXPECT_EQ(http3 ? 1 : 0, test_server_->counter("cluster.cluster_0.ssl.session_reused")->value());
}

TEST_P(UpstreamTlsParamsIntegrationTest, SessionResumedByDefault) {
  initializeWith([](UpstreamTlsContext&) {});
  sendRequestsOnTwoUpstreamConnections();
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.ssl.session_reused")->value());
}

TEST_P(UpstreamTlsParamsIntegrationTest, MaxSessionKeysZeroDisablesResumption) {
  initializeWith([](UpstreamTlsContext& tls_context) {
    tls_context.mutable_max_session_keys()->set_value(0);
  });
  sendRequestsOnTwoUpstreamConnections();
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.ssl.session_reused")->value());
}

} // namespace
} // namespace Envoy
