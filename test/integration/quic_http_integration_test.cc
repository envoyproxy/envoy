#include "test/integration/quic_http_integration_test.h"

#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>

#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/platform.h"
#include "envoy/extensions/udp_packet_writer/v3/udp_default_writer_factory.pb.h"

#include "source/common/quic/envoy_quic_client_connection.h"
#include "source/common/quic/envoy_quic_packet_writer.h"

#include "test/test_common/logging.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/match.h"
#include "quiche/quic/core/quic_packet_writer_wrapper.h"
#include "quiche/quic/test_tools/quic_connection_peer.h"
#include "udpa/type/v1/typed_struct.pb.h"
#include "xds/type/v3/typed_struct.pb.h"

namespace Envoy {

using Extensions::TransportSockets::Tls::ContextImplPeer;
using testing::AnyOf;
using testing::Eq;
using testing::Ge;

namespace Quic {

namespace {

enum class QuicTransportConfigWrapper { None, Xds, Udpa };

void wrapQuicTransportSocketConfig(envoy::config::listener::v3::FilterChain& filter_chain,
                                   QuicTransportConfigWrapper wrapper) {
  if (wrapper == QuicTransportConfigWrapper::None) {
    return;
  }
  auto* transport_socket = filter_chain.mutable_transport_socket();
  const auto quic_config = MessageUtil::anyConvert<
      envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
      transport_socket->typed_config());
  const auto pack = [&](auto& typed_struct) {
    typed_struct.set_type_url(transport_socket->typed_config().type_url());
    MessageUtil::jsonConvert(quic_config, *typed_struct.mutable_value());
    std::ignore = transport_socket->mutable_typed_config()->PackFrom(typed_struct);
  };
  if (wrapper == QuicTransportConfigWrapper::Xds) {
    xds::type::v3::TypedStruct typed_struct;
    pack(typed_struct);
  } else {
    udpa::type::v1::TypedStruct typed_struct;
    pack(typed_struct);
  }
}

// Enables JA3 and JA4 fingerprinting on the QUIC transport socket of the first filter chain.
void enableClientHelloFingerprinting(ConfigHelper& config_helper) {
  config_helper.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ts = bootstrap.mutable_static_resources()
                   ->mutable_listeners(0)
                   ->mutable_filter_chains(0)
                   ->mutable_transport_socket();
    auto quic_transport_socket_config = MessageUtil::anyConvert<
        envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
        *ts->mutable_typed_config());
    quic_transport_socket_config.mutable_enable_ja3_fingerprinting()->set_value(true);
    quic_transport_socket_config.mutable_enable_ja4_fingerprinting()->set_value(true);
    std::ignore = ts->mutable_typed_config()->PackFrom(quic_transport_socket_config);
  });
}

// The JA3 hash is an MD5 digest. The JA4 fingerprint starts with `q` for QUIC, followed by the TLS
// version, SNI presence, cipher and extension counts and the first and last ALPN characters.
constexpr absl::string_view JA3Regex = "[0-9a-f]{32}";
constexpr absl::string_view JA4Regex = "q13[di][0-9]{4}h3_[0-9a-f]{12}_[0-9a-f]{12}";

void expectFingerprintHeaders(const Http::RequestHeaderMap& headers) {
  ASSERT_EQ(1, headers.get(Http::LowerCaseString("x-ja3")).size());
  ASSERT_EQ(1, headers.get(Http::LowerCaseString("x-ja4")).size());
  EXPECT_THAT(headers.get(Http::LowerCaseString("x-ja3"))[0]->value().getStringView(),
              testing::MatchesRegex(std::string(JA3Regex)));
  EXPECT_THAT(headers.get(Http::LowerCaseString("x-ja4"))[0]->value().getStringView(),
              testing::MatchesRegex(std::string(JA4Regex)));
}

bool dualStackUdpIsBindable() {
  const auto address = Network::Test::getAnyAddress(Network::Address::IpVersion::v6, true);
  auto& syscalls = Api::OsSysCallsSingleton::get();
  const auto fd = syscalls.socket(AF_INET6, SOCK_DGRAM, 0).return_value_;
  if (!SOCKET_VALID(fd)) {
    return false;
  }
  const int v6only = 0;
  const bool supported =
      syscalls.setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only)).return_value_ ==
          0 &&
      syscalls.bind(fd, address->sockAddr(), address->sockAddrLen()).return_value_ == 0;
  syscalls.close(fd);
  return supported;
}

// Returns true if a socket can bind() to `address`.
[[maybe_unused]] bool addressIsBindable(const std::string& address) {
  const auto addr = Network::Utility::parseInternetAddressNoThrow(address, /*port=*/0);
  if (addr == nullptr || addr->ip() == nullptr) {
    return false;
  }
  const auto family = addr->ip()->version() == Network::Address::IpVersion::v4 ? AF_INET : AF_INET6;
  auto& syscalls = Api::OsSysCallsSingleton::get();
  const auto fd = syscalls.socket(family, SOCK_DGRAM, 0).return_value_;
  if (!SOCKET_VALID(fd)) {
    return false;
  }
  const auto rc = syscalls.bind(fd, addr->sockAddr(), addr->sockAddrLen()).return_value_;
  syscalls.close(fd);
  return rc == 0;
}

// Sums the values of the counters whose names start with `prefix`.
uint64_t counterSum(IntegrationTestServer& server, absl::string_view prefix) {
  uint64_t sum = 0;
  for (const Stats::CounterSharedPtr& counter : server.counters()) {
    if (absl::StartsWith(counter->name(), prefix)) {
      sum += counter->value();
    }
  }
  return sum;
}

// Returns the value of the counter, or 0 if it does not exist.
uint64_t counterValue(IntegrationTestServer& server, const std::string& name) {
  Stats::CounterSharedPtr counter = server.counter(name);
  return counter == nullptr ? 0 : counter->value();
}

// Sums the ssl.certificate.<cert_name>.selected counters.
uint64_t certificateSelections(const std::vector<Stats::CounterSharedPtr>& counters) {
  uint64_t sum = 0;
  for (const Stats::CounterSharedPtr& counter : counters) {
    const std::string name = counter->name();
    if (absl::StrContains(name, "ssl.certificate.") && absl::EndsWith(name, ".selected")) {
      sum += counter->value();
    }
  }
  return sum;
}

} // namespace

class QuicHttpIntegrationSPATest
    : public QuicHttpIntegrationTestBase,
      public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool, bool>> {
public:
  QuicHttpIntegrationSPATest()
      : QuicHttpIntegrationTestBase(std::get<0>(GetParam()), ConfigHelper::quicHttpProxyConfig()) {
    quiche_handles_migration_ = std::get<2>(GetParam());
    migration_config_.allow_server_preferred_address = quiche_handles_migration_;
  }

  void SetUp() override {
    config_helper_.addRuntimeOverride(
        "envoy.reloadable_features.quic_send_server_preferred_address_to_all_clients",
        std::get<1>(GetParam()) ? "true" : "false");
  }
};

INSTANTIATE_TEST_SUITE_P(QuicHttpIntegrationTests, QuicHttpIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

INSTANTIATE_TEST_SUITE_P(QuicHttpMultiAddressesIntegrationTest,
                         QuicHttpMultiAddressesIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

static std::string spaTestParamsToString(
    const ::testing::TestParamInfo<std::tuple<Network::Address::IpVersion, bool, bool>>& params) {
  return absl::StrCat(TestUtility::ipVersionToString(std::get<0>(params.param)), "_",
                      std::get<1>(params.param) ? "all_clients_impl" : "quiche_client_impl", "_",
                      std::get<2>(params.param) ? "migration_by_quiche" : "migration_in_house");
}

INSTANTIATE_TEST_SUITE_P(
    QuicHttpIntegrationSPATests, QuicHttpIntegrationSPATest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                     testing::Values(true, false), testing::Values(true, false)),
    spaTestParamsToString);

TEST_P(QuicHttpIntegrationTest, GetRequestAndEmptyResponse) {
  useAccessLog("%DOWNSTREAM_TLS_VERSION% %DOWNSTREAM_TLS_CIPHER% %DOWNSTREAM_TLS_SESSION_ID%");
  testRouterHeaderOnlyRequestAndResponse();
  std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, testing::MatchesRegex("TLSv1.3 TLS_(AES_128_GCM|CHACHA20_POLY1305)_SHA256 -"));
}

TEST_P(QuicHttpIntegrationTest, ClientHelloFingerprintsAreNotComputedByDefault) {
  useAccessLog("%TLS_JA3_FINGERPRINT% %TLS_JA4_FINGERPRINT%");
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_EQ("- -", waitForAccessLog(access_log_name_));
}

TEST_P(QuicHttpIntegrationTest, ClientHelloFingerprints) {
  enableClientHelloFingerprinting(config_helper_);
  useAccessLog("%TLS_JA3_FINGERPRINT% %TLS_JA4_FINGERPRINT%");
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_THAT(waitForAccessLog(access_log_name_),
              testing::MatchesRegex(absl::StrCat(JA3Regex, " ", JA4Regex)));
}

// A resumed connection sends its ClientHello again, so its fingerprints are available to filters
// decoding a 0-RTT request, and enabling fingerprinting does not prevent resumption.
TEST_P(QuicHttpIntegrationTest, ClientHelloFingerprintsOnZeroRttRequest) {
  // Make sure all connections use the same PersistentQuicInfoImpl.
  concurrency_ = 1;
  enableClientHelloFingerprinting(config_helper_);
  // The request headers are added from the connection's fingerprints while the request is decoded.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* vhost = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        auto* ja3 = vhost->add_request_headers_to_add()->mutable_header();
        ja3->set_key("x-ja3");
        ja3->set_value("%TLS_JA3_FINGERPRINT%");
        auto* ja4 = vhost->add_request_headers_to_add()->mutable_header();
        ja4->set_key("x-ja4");
        ja4->set_value("%TLS_JA4_FINGERPRINT%");
      });
  initialize();

  // The first connection does a full handshake and receives a session ticket.
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  expectFingerprintHeaders(upstream_request_->headers());
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  codec_client_->close();

  // The second connection resumes and sends its request as early data.
  codec_client_ = makeRawHttp3Connection(makeClientConnection(lookupPort("http")), std::nullopt,
                                         /*wait_for_1rtt_key*/ false);
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader(Http::Headers::get().EarlyData, "1"));
  // The resumed ClientHello offers a pre-shared key and early data, so its fingerprints differ from
  // those of the first connection.
  expectFingerprintHeaders(upstream_request_->headers());
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_TRUE(static_cast<quic::QuicCryptoClientStream*>(
                  quic::test::QuicSessionPeer::GetMutableCryptoStream(quic_session))
                  ->EarlyDataAccepted());
  codec_client_->close();
}

TEST_P(QuicHttpIntegrationTest, DualStackListenerServesIpv4ClientUsingDefaultWriter) {
  if (version_ != Network::Address::IpVersion::v4) {
    GTEST_SKIP() << "This regression requires an IPv4 client.";
  }
  if (!dualStackUdpIsBindable()) {
    GTEST_SKIP() << "An IPv6 UDP socket with IPV6_V6ONLY=0 cannot bind [::]:0.";
  }
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    listener->mutable_address()->mutable_socket_address()->set_address("::");
    listener->mutable_address()->mutable_socket_address()->set_ipv4_compat(true);
    // Force the sendmsg path on Linux too, where automatic writer selection may use GSO.
    auto* writer =
        listener->mutable_udp_listener_config()->mutable_udp_packet_packet_writer_config();
    writer->set_name("envoy.udp_packet_writer.default");
    std::ignore = writer->mutable_typed_config()->PackFrom(
        envoy::extensions::udp_packet_writer::v3::UdpDefaultWriterFactory());
  });
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData(5, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("aaaaa", response->body());
  EXPECT_EQ("127.0.0.1", quic_connection_->peer_address().host().ToString());
  codec_client_->close();
}

TEST_P(QuicHttpIntegrationTest, GetPeerAndLocalCertsInfo) {
  // These are not implemented yet, but configuring them shouldn't cause crash.
  useAccessLog("%DOWNSTREAM_PEER_CERT% %DOWNSTREAM_PEER_CERT_CHAIN% %DOWNSTREAM_PEER_ISSUER% "
               "%DOWNSTREAM_PEER_SERIAL% "
               "%DOWNSTREAM_PEER_FINGERPRINT_1% %DOWNSTREAM_PEER_FINGERPRINT_256% "
               "%DOWNSTREAM_LOCAL_SUBJECT% %DOWNSTREAM_PEER_SUBJECT% %DOWNSTREAM_LOCAL_URI_SAN% "
               "%DOWNSTREAM_PEER_URI_SAN%");
  testRouterHeaderOnlyRequestAndResponse();
  std::string log = waitForAccessLog(access_log_name_);
  EXPECT_EQ("- - - - - - - - - -", log);
}

TEST_P(QuicHttpIntegrationTest, Draft29NotSupportedByDefault) {
  supported_versions_ = {quic::ParsedQuicVersion::Draft29()};
  initialize();
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_TRUE(codec_client_->disconnected());
  EXPECT_EQ(quic::QUIC_INVALID_VERSION,
            static_cast<EnvoyQuicClientSession*>(codec_client_->connection())->error());
}

TEST_P(QuicHttpIntegrationTest, RuntimeEnableDraft29) {
  supported_versions_ = {quic::ParsedQuicVersion::Draft29()};
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.FLAGS_envoy_quiche_reloadable_flag_quic_disable_version_draft_29",
      "false");
  initialize();

  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_EQ(transport_socket_factory_->clientContextConfig()->serverNameIndication(),
            codec_client_->connection()->requestedServerName());
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  codec_client_->close();
  test_server_->waitForCounter("http3.quic_version_h3_29", Eq(1u));
}

TEST_P(QuicHttpIntegrationTest, CertCompressionEnabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.tls_certificate_compression_brotli",
                                    "true");
  initialize();

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert brotli compression successful"},
                                  {"trace", "Cert brotli decompression successful"}}),
      { testRouterHeaderOnlyRequestAndResponse(); });
}

TEST_P(QuicHttpIntegrationTest, CertCompressionDefaultsToZlib) {
  initialize();
  transport_socket_factory_.reset(static_cast<QuicClientTransportSocketFactory*>(
      IntegrationUtil::createQuicUpstreamTransportSocketFactory(*api_, clientTlsStatsStore(),
                                                                context_manager_, thread_local_,
                                                                ssl_client_option_.setAlpn(true))
          .release()));
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert zlib compression successful"},
                                  {"trace", "Cert zlib decompression successful"}}),
      { testRouterHeaderOnlyRequestAndResponse(); });
}

TEST_P(QuicHttpIntegrationTest, CertCompressionExplicitBrotli) {
  envoy::extensions::transport_sockets::tls::v3::CertificateCompression compression;
  compression.mutable_brotli()->set_value(true);
  configureCertificateCompression(compression);
  ssl_client_option_.setCertificateCompression(compression);
  initialize();
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert brotli compression successful"},
                                  {"trace", "Cert brotli decompression successful"}}),
      { testRouterHeaderOnlyRequestAndResponse(); });
}

TEST_P(QuicHttpIntegrationTest, CertCompressionListenerDisabled) {
  envoy::extensions::transport_sockets::tls::v3::CertificateCompression compression;
  compression.mutable_zlib()->set_value(false);
  configureCertificateCompression(compression);
  initialize();
  EXPECT_LOG_NOT_CONTAINS("trace", "compression successful",
                          { testRouterHeaderOnlyRequestAndResponse(); });
}

TEST_P(QuicHttpIntegrationTest, CertCompressionListenerDisabledXdsTypedStruct) {
  envoy::extensions::transport_sockets::tls::v3::CertificateCompression compression;
  compression.mutable_zlib()->set_value(false);
  configureCertificateCompression(compression);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    wrapQuicTransportSocketConfig(
        *bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0),
        QuicTransportConfigWrapper::Xds);
  });
  initialize();
  EXPECT_LOG_NOT_CONTAINS("trace", "compression successful",
                          { testRouterHeaderOnlyRequestAndResponse(); });
}

TEST_P(QuicHttpIntegrationTest, CertCompressionListenerDisabledUdpaTypedStruct) {
  envoy::extensions::transport_sockets::tls::v3::CertificateCompression compression;
  compression.mutable_zlib()->set_value(false);
  configureCertificateCompression(compression);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    wrapQuicTransportSocketConfig(
        *bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0),
        QuicTransportConfigWrapper::Udpa);
  });
  initialize();
  EXPECT_LOG_NOT_CONTAINS("trace", "compression successful",
                          { testRouterHeaderOnlyRequestAndResponse(); });
}

TEST_P(QuicHttpIntegrationTest, CertCompressionClientDisabled) {
  envoy::extensions::transport_sockets::tls::v3::CertificateCompression compression;
  compression.mutable_zlib()->set_value(false);
  ssl_client_option_.setCertificateCompression(compression);
  initialize();
  transport_socket_factory_.reset(static_cast<QuicClientTransportSocketFactory*>(
      IntegrationUtil::createQuicUpstreamTransportSocketFactory(*api_, clientTlsStatsStore(),
                                                                context_manager_, thread_local_,
                                                                ssl_client_option_.setAlpn(true))
          .release()));
  EXPECT_LOG_NOT_CONTAINS("trace", "compression successful",
                          { testRouterHeaderOnlyRequestAndResponse(); });
}

TEST_P(QuicHttpIntegrationTest, ZeroRtt) {
  // Make sure all connections use the same PersistentQuicInfoImpl.
  concurrency_ = 1;
  const Http::TestResponseHeaderMapImpl too_early_response_headers{{":status", "425"}};

  initialize();
  // Start the first connection.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  EXPECT_EQ(transport_socket_factory_->clientContextConfig()->serverNameIndication(),
            codec_client_->connection()->requestedServerName());
  // Send a complete request on the first connection.
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  // Close the first connection.
  codec_client_->close();

  // Start a second connection.
  codec_client_ = makeRawHttp3Connection(makeClientConnection((lookupPort("http"))), std::nullopt,
                                         /*wait_for_1rtt_key*/ false);
  // Send a complete request on the second connection.
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader(Http::Headers::get().EarlyData, "1"));
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  // Ensure 0-RTT was used by second connection.
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_TRUE(static_cast<quic::QuicCryptoClientStream*>(
                  quic::test::QuicSessionPeer::GetMutableCryptoStream(quic_session))
                  ->EarlyDataAccepted());
  EXPECT_NE(quic_session->ssl(), nullptr);
  EXPECT_TRUE(quic_session->ssl()->peerCertificateValidated());
  // Close the second connection.
  codec_client_->close();
  if (version_ == Network::Address::IpVersion::v4) {
    test_server_->waitForCounter(
        "listener.127.0.0.1_0.http3.downstream.rx.quic_connection_close_error_"
        "code_QUIC_NO_ERROR",
        Eq(2u));
  } else {
    test_server_->waitForCounter("listener.[__1]_0.http3.downstream.rx.quic_connection_close_"
                                 "error_code_QUIC_NO_ERROR",
                                 Eq(2u));
  }

  test_server_->waitForCounter("http3.quic_version_rfc_v1", Eq(2u));

  // Start the third connection.
  codec_client_ = makeRawHttp3Connection(makeClientConnection((lookupPort("http"))), std::nullopt,
                                         /*wait_for_1rtt_key*/ false);
  auto response3 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader(Http::Headers::get().EarlyData, "1"));
  upstream_request_->encodeHeaders(too_early_response_headers, true);
  ASSERT_TRUE(response3->waitForEndStream());
  // This is downstream sending early data, so the 425 response should be forwarded back to the
  // client.
  EXPECT_EQ("425", response3->headers().getStatusValue());
  codec_client_->close();

  // Start the fourth connection.
  codec_client_ = makeRawHttp3Connection(makeClientConnection((lookupPort("http"))), std::nullopt,
                                         /*wait_for_1rtt_key*/ false);
  Http::TestRequestHeaderMapImpl request{{":method", "GET"},
                                         {":path", "/test/long/url"},
                                         {":scheme", "http"},
                                         {":authority", "host"},
                                         {"Early-Data", "2"}};
  auto response4 = codec_client_->makeHeaderOnlyRequest(request);
  waitForNextUpstreamRequest(0);
  // If the request already has Early-Data header, no additional Early-Data header should be added
  // and the header should be forwarded as is.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader(Http::Headers::get().EarlyData, "2"));
  upstream_request_->encodeHeaders(too_early_response_headers, true);
  ASSERT_TRUE(response4->waitForEndStream());
  // 425 response should be forwarded back to the client.
  EXPECT_EQ("425", response4->headers().getStatusValue());
  codec_client_->close();
}

TEST_P(QuicHttpIntegrationTest, EarlyDataDisabled) {
  // Make sure all connections use the same PersistentQuicInfoImpl.
  concurrency_ = 1;
  configureTlsOptions(/*early_data_enabled=*/false, /*resumption_enabled=*/true);
  initialize();
  // Start the first connection.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  EXPECT_EQ(transport_socket_factory_->clientContextConfig()->serverNameIndication(),
            codec_client_->connection()->requestedServerName());
  // Send a complete request on the first connection.
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  // Close the first connection.
  codec_client_->close();

  // Start a second connection.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  // Send a complete request on the second connection.
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  // Ensure the 2nd connection is using resumption ticket but doesn't accept early data.
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_TRUE(quic_session->IsResumption());
  EXPECT_FALSE(quic_session->EarlyDataAccepted());
  // Close the second connection.
  codec_client_->close();
}

// The listener records the TLS handshake stats of QUIC connections, like those of TCP TLS
// connections.
TEST_P(QuicHttpIntegrationTest, DownstreamTlsHandshakeStats) {
  // Make sure all connections use the same PersistentQuicInfoImpl, so the second one resumes.
  concurrency_ = 1;
  initialize();
  // QUIC connections do not use the configured ecdh_curves, so restrict the client to P-256 to
  // know the key exchange group of the handshakes.
  transport_socket_factory_->getCryptoConfig()->set_preferred_groups({SSL_GROUP_SECP256R1});
  // TLS 1.3 cipher suites cannot be configured, so count the ones the client negotiated.
  absl::flat_hash_map<std::string, uint64_t> ciphers;
  for (int i = 0; i < 2; ++i) {
    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
    ++ciphers[std::string(codec_client_->connection()->ssl()->ciphersuiteString())];
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    waitForNextUpstreamRequest(0);
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    codec_client_->close();
  }

  test_server_->waitForCounter(listenerStatPrefix("ssl.handshake"), Eq(2u));
  EXPECT_EQ(1u, counterValue(*test_server_, listenerStatPrefix("ssl.session_reused")));
  EXPECT_EQ(2u, counterValue(*test_server_, listenerStatPrefix("ssl.versions.TLSv1.3")));
  for (const auto& [cipher, count] : ciphers) {
    EXPECT_THAT(cipher, AnyOf("TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384",
                              "TLS_CHACHA20_POLY1305_SHA256"));
    EXPECT_EQ(count, counterValue(*test_server_, listenerStatPrefix("ssl.ciphers." + cipher)));
  }
  EXPECT_EQ(2u, counterSum(*test_server_, listenerStatPrefix("ssl.ciphers.")));
  EXPECT_EQ(2u, counterValue(*test_server_, listenerStatPrefix("ssl.curves.P-256")));
  EXPECT_EQ(2u, counterSum(*test_server_, listenerStatPrefix("ssl.curves.")));
  // The client presents no certificate, so there is no peer signature either.
  EXPECT_EQ(2u, counterValue(*test_server_, listenerStatPrefix("ssl.no_certificate")));
  EXPECT_EQ(0u, counterSum(*test_server_, listenerStatPrefix("ssl.sigalgs.")));
  // The test client records the signature of the listener's RSA certificate. The resumed handshake
  // has no signature, but reports the one of the session it resumes, like TCP TLS connections do.
  Stats::CounterSharedPtr client_sigalgs =
      TestUtility::findCounter(clientTlsStatsStore(), "ssl.sigalgs.rsa_pss_rsae_sha256");
  ASSERT_NE(nullptr, client_sigalgs);
  EXPECT_EQ(2u, client_sigalgs->value());
}

// The cluster records the TLS handshake stats of upstream QUIC connections, like those of TCP TLS
// connections.
TEST_P(QuicHttpIntegrationTest, UpstreamTlsHandshakeStats) {
  setUpstreamProtocol(Http::CodecType::HTTP3);
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  // Neither end of an upstream QUIC connection can be configured with a key exchange group or a
  // cipher suite, so take the negotiated ones from the upstream.
  std::string cipher;
  std::string group;
  ASSERT_TRUE(fake_upstream_connection_->sharedConnection().executeOnDispatcher(
      [&cipher, &group](Network::Connection& connection) {
        cipher = std::string(connection.ssl()->ciphersuiteString());
        group = std::string(connection.ssl()->tlsGroupString());
      }));
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  codec_client_->close();

  test_server_->waitForCounter("cluster.cluster_0.ssl.handshake", Eq(1u));
  EXPECT_EQ(0u, counterValue(*test_server_, "cluster.cluster_0.ssl.session_reused"));
  EXPECT_EQ(1u, counterValue(*test_server_, "cluster.cluster_0.ssl.versions.TLSv1.3"));
  EXPECT_THAT(cipher, AnyOf("TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384",
                            "TLS_CHACHA20_POLY1305_SHA256"));
  EXPECT_EQ(1u, counterValue(*test_server_, "cluster.cluster_0.ssl.ciphers." + cipher));
  EXPECT_EQ(1u, counterSum(*test_server_, "cluster.cluster_0.ssl.ciphers."));
  EXPECT_FALSE(group.empty());
  EXPECT_EQ(1u, counterValue(*test_server_, "cluster.cluster_0.ssl.curves." + group));
  EXPECT_EQ(1u, counterSum(*test_server_, "cluster.cluster_0.ssl.curves."));
  // The upstream presents its RSA certificate and signs the handshake with it.
  EXPECT_EQ(0u, counterValue(*test_server_, "cluster.cluster_0.ssl.no_certificate"));
  EXPECT_EQ(1u, counterValue(*test_server_, "cluster.cluster_0.ssl.sigalgs.rsa_pss_rsae_sha256"));
  EXPECT_EQ(1u, counterSum(*test_server_, "cluster.cluster_0.ssl.sigalgs."));
}

TEST_P(QuicHttpIntegrationTest, TlsHandshakeStatsDisabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_tls_handshake_stats", "false");
  setUpstreamProtocol(Http::CodecType::HTTP3);
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  codec_client_->close();

  // Both handshakes completed before the request was forwarded.
  EXPECT_EQ(0u, test_server_->counter(listenerStatPrefix("ssl.handshake"))->value());
  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.ssl.handshake")->value());
}

// Not only test multiple quic connections, but disconnect and reconnect to
// trigger resumption.
TEST_P(QuicHttpIntegrationTest, MultipleUpstreamQuicConnections) {
  setUpstreamProtocol(Http::CodecType::HTTP3);
  testMultipleUpstreamQuicConnections();
}

TEST_P(QuicHttpIntegrationTest, MultipleQuicConnectionsDefaultMode) {
  testMultipleQuicConnections();
}

// Ensure multiple quic connections work, regardless of platform BPF support
TEST_P(QuicHttpMultiAddressesIntegrationTest, MultipleQuicConnectionsDefaultMode) {
  testMultipleQuicConnections();
}

TEST_P(QuicHttpIntegrationTest, MultipleQuicConnectionsNoBPF) {
  // Note: This setting is a no-op on platforms without BPF
  class DisableBpf {
  public:
    DisableBpf() { ActiveQuicListenerFactory::setDisableKernelBpfPacketRoutingForTest(true); }
    ~DisableBpf() { ActiveQuicListenerFactory::setDisableKernelBpfPacketRoutingForTest(false); }
  };

  DisableBpf disable;
  testMultipleQuicConnections();
}

TEST_P(QuicHttpMultiAddressesIntegrationTest, MultipleQuicConnectionsNoBPF) {
  // Note: This setting is a no-op on platforms without BPF
  class DisableBpf {
  public:
    DisableBpf() { ActiveQuicListenerFactory::setDisableKernelBpfPacketRoutingForTest(true); }
    ~DisableBpf() { ActiveQuicListenerFactory::setDisableKernelBpfPacketRoutingForTest(false); }
  };

  DisableBpf disable;
  testMultipleQuicConnections();
}

// Tests that the packets from a connection with CID longer than 8 bytes are routed to the same
// worker.
TEST_P(QuicHttpIntegrationTest, MultiWorkerWithLongConnectionId) {
  setConcurrency(8);
  config_helper_.addConfigModifier([=](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    // SO_REUSEPORT is needed because concurrency > 1.
    bootstrap.mutable_static_resources()
        ->mutable_listeners(0)
        ->mutable_enable_reuse_port()
        ->set_value(true);
  });

  initialize();
  // Setup 9-byte CID for the next connection.
  designated_connection_ids_.push_back(quic::test::TestConnectionIdNineBytesLong(2u));
  testRouterHeaderOnlyRequestAndResponse();
}

TEST_P(QuicHttpIntegrationTest, MimicNatRebinding) {
  // Explicitly disable QUICHE to do any kind of migration.
  migration_config_ = quicConnectionMigrationDisableAllConfig();
  setConcurrency(2);
  initialize();
  uint32_t old_port = lookupPort("http");
  codec_client_ = makeHttpConnection(old_port);

  // Verify the default path degrading timeout is set correctly.
  EXPECT_EQ(4u, quic::test::QuicSentPacketManagerPeer::GetNumPtosForPathDegrading(
                    &quic_connection_->sent_packet_manager()));

  Network::Address::InstanceConstSharedPtr last_peer_addr = quic_connection_->getLastPeerAddress();
  Network::Address::InstanceConstSharedPtr last_local_addr =
      quic_connection_->getLastLocalAddress();
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "host"}});
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  codec_client_->sendData(*request_encoder_, 1024u, false);
  while (!quic_connection_->IsHandshakeConfirmed()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  EXPECT_EQ(last_peer_addr.get(), quic_connection_->getLastPeerAddress().get());
  EXPECT_EQ(last_local_addr.get(), quic_connection_->getLastLocalAddress().get());

  // Change to a new port by switching socket, and connection should still continue.
  Network::Address::InstanceConstSharedPtr local_addr =
      Network::Test::getCanonicalLoopbackAddress(version_);
  quic_connection_->switchConnectionSocket(
      createConnectionSocket(server_addr_, local_addr, nullptr));
  EXPECT_NE(old_port, local_addr->ip()->port());
  // Send the rest data.
  codec_client_->sendData(*request_encoder_, 1024u, true);
  waitForNextUpstreamRequest(0, TestUtility::DefaultTimeout);
  // Send response headers, and end_stream if there is no response body.
  const Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  size_t response_size{5u};
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData(response_size, true);
  ASSERT_TRUE(response->waitForEndStream());
  verifyResponse(std::move(response), "200", response_headers, std::string(response_size, 'a'));
  EXPECT_NE(last_peer_addr.get(), quic_connection_->getLastPeerAddress().get());
  EXPECT_NE(last_local_addr.get(), quic_connection_->getLastLocalAddress().get());

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(1024u * 2, upstream_request_->bodyLength());

  // Switch to a socket with bad socket options.
  auto option = std::make_shared<Network::MockSocketOption>();
  EXPECT_CALL(*option, setOption(_, _))
      .WillRepeatedly(
          [](Network::Socket&, envoy::config::core::v3::SocketOption::SocketState state) {
            if (state == envoy::config::core::v3::SocketOption::STATE_LISTENING) {
              return false;
            }
            return true;
          });
  auto options = std::make_shared<Network::Socket::Options>();
  options->push_back(option);
  quic_connection_->switchConnectionSocket(
      createConnectionSocket(server_addr_, local_addr, options));
  EXPECT_TRUE(codec_client_->disconnected());
  cleanupUpstreamAndDownstream();
}

class QuicHttpIntegrationPortMigrationTest
    : public QuicHttpIntegrationTestBase,
      public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool>> {
public:
  QuicHttpIntegrationPortMigrationTest()
      : QuicHttpIntegrationTestBase(std::get<0>(GetParam()), ConfigHelper::quicHttpProxyConfig()) {
    quiche_handles_migration_ = std::get<1>(GetParam());
    if (quiche_handles_migration_) {
      migration_config_.allow_port_migration = true;
      migration_config_.migrate_session_on_network_change = false;
      migration_config_.max_port_migrations_per_session = kMaxNumSocketSwitches;
    }
  }
};

static std::string portMigrationTestParamsToString(
    const ::testing::TestParamInfo<std::tuple<Network::Address::IpVersion, bool>>& params) {
  return absl::StrCat(TestUtility::ipVersionToString(std::get<0>(params.param)), "_",
                      std::get<1>(params.param) ? "migration_by_quiche" : "migration_in_house");
}

INSTANTIATE_TEST_SUITE_P(
    QuicHttpIntegrationPortMigrationTest, QuicHttpIntegrationPortMigrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                     testing::Values(true, false)),
    portMigrationTestParamsToString);

TEST_P(QuicHttpIntegrationPortMigrationTest, PortMigrationOnPathDegrading) {
  setConcurrency(2);
  initialize();
  client_quic_options_.mutable_num_timeouts_to_trigger_port_migration()->set_value(2);
  uint32_t old_port = lookupPort("http");
  auto options = std::make_shared<Network::Socket::Options>();
  auto option = std::make_shared<Network::MockSocketOption>();
  options->push_back(option);
  EXPECT_CALL(*option, setOption(_, _)).Times(3u);
  codec_client_ = makeHttpConnection(makeClientConnectionWithOptions(old_port, options));

  // Make sure that the port migration config is plumbed through.
  EXPECT_EQ(2u, quic::test::QuicSentPacketManagerPeer::GetNumPtosForPathDegrading(
                    &quic_connection_->sent_packet_manager()));

  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "host"}});
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  codec_client_->sendData(*request_encoder_, 1024u, false);

  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());

  for (uint8_t i = 0; i < kMaxNumSocketSwitches; i++) {
    auto old_self_addr = quic_connection_->self_address();
    EXPECT_CALL(*option, setOption(_, _)).Times(3u);
    quic_connection_->OnPathDegradingDetected();
    ASSERT_TRUE(quic_connection_->waitForPathResponse());
    auto self_addr = quic_connection_->self_address();
    EXPECT_NE(old_self_addr, self_addr);
    ASSERT_TRUE(quic_connection_->waitForNewCid());
  }

  // port migration is disabled once socket switch limit is reached.
  EXPECT_CALL(*option, setOption(_, _)).Times(0);
  quic_connection_->OnPathDegradingDetected();

  // Send the rest data.
  codec_client_->sendData(*request_encoder_, 1024u, true);
  waitForNextUpstreamRequest(0, TestUtility::DefaultTimeout);
  // Send response headers, and end_stream if there is no response body.
  const Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  size_t response_size{5u};
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData(response_size, true);
  ASSERT_TRUE(response->waitForEndStream());
  verifyResponse(std::move(response), "200", response_headers, std::string(response_size, 'a'));

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(1024u * 2, upstream_request_->bodyLength());
}

// Test that port migration will not be triggered if not configured.
TEST_P(QuicHttpIntegrationPortMigrationTest, NoPortMigrationWithoutConfig) {
  setConcurrency(2);
  initialize();
  migration_config_.allow_port_migration = false;
  client_quic_options_.mutable_num_timeouts_to_trigger_port_migration()->set_value(0);
  uint32_t old_port = lookupPort("http");
  codec_client_ = makeHttpConnection(old_port);
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "host"}});
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  codec_client_->sendData(*request_encoder_, 1024u, false);

  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());
  auto old_self_addr = quic_connection_->self_address();
  quic_connection_->OnPathDegradingDetected();
  ASSERT_FALSE(
      quic_connection_->waitForPathResponse(std::chrono::milliseconds(2000 * TIMEOUT_FACTOR)));
  auto self_addr = quic_connection_->self_address();
  EXPECT_EQ(old_self_addr, self_addr);

  // Send the rest data.
  codec_client_->sendData(*request_encoder_, 1024u, true);
  waitForNextUpstreamRequest(0, TestUtility::DefaultTimeout);
  // Send response headers, and end_stream if there is no response body.
  const Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  size_t response_size{5u};
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData(response_size, true);
  ASSERT_TRUE(response->waitForEndStream());
  verifyResponse(std::move(response), "200", response_headers, std::string(response_size, 'a'));

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(1024u * 2, upstream_request_->bodyLength());
}

// Test that port migration will fail if the new socket is not usable.
TEST_P(QuicHttpIntegrationPortMigrationTest, PortMigrationFailureOnPathDegrading) {
  setConcurrency(2);
  validation_failure_on_path_response_ = true;
  initialize();
  client_quic_options_.mutable_num_timeouts_to_trigger_port_migration()->set_value(2);
  uint32_t old_port = lookupPort("http");
  codec_client_ = makeHttpConnection(old_port);
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "host"}});
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  codec_client_->sendData(*request_encoder_, 1024u, false);

  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());
  auto old_self_addr = quic_connection_->self_address();
  quic_connection_->OnPathDegradingDetected();
  ASSERT_TRUE(quic_connection_->waitForPathResponse());
  auto self_addr = quic_connection_->self_address();
  // The path validation will fail and thus client self address will not change.
  EXPECT_EQ(old_self_addr, self_addr);

  // Send the rest data.
  codec_client_->sendData(*request_encoder_, 1024u, true);
  waitForNextUpstreamRequest(0, TestUtility::DefaultTimeout);
  // Send response headers, and end_stream if there is no response body.
  const Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  size_t response_size{5u};
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData(response_size, true);
  ASSERT_TRUE(response->waitForEndStream());
  verifyResponse(std::move(response), "200", response_headers, std::string(response_size, 'a'));

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(1024u * 2, upstream_request_->bodyLength());
}

TEST_P(QuicHttpIntegrationTest, AdminDrainDrainsListeners) {
  testAdminDrain(Http::CodecType::HTTP1);
}

TEST_P(QuicHttpIntegrationTest, CertVerificationFailure) {
  san_to_match_ = "www.random_domain.com";
  initialize();
  codec_client_ = makeRawHttpConnection(makeClientConnection((lookupPort("http"))), std::nullopt);
  EXPECT_FALSE(codec_client_->connected());
  std::string failure_reason = "QUIC_TLS_CERTIFICATE_UNKNOWN with details: TLS handshake failure "
                               "(ENCRYPTION_HANDSHAKE) 46: "
                               "certificate unknown. SSLErrorStack:";
  EXPECT_THAT(codec_client_->connection()->transportFailureReason(),
              testing::HasSubstr(failure_reason));
}

TEST_P(QuicHttpIntegrationTest, ResetRequestWithoutAuthorityHeader) {
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder = codec_client_->startRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"}, {":path", "/dynamo/url"}, {":scheme", "http"}});
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(response->waitForReset());
  ASSERT_FALSE(response->complete());
  codec_client_->close();
}

TEST_P(QuicHttpIntegrationTest, ResetRequestWithInvalidCharacter) {
  // The test client uses Envoy's HTTP/3 codec, which validates the headers it encodes. Turn that
  // off so the invalid header reaches the server codec under test.
  disableCodecHeaderValidation();

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  std::string value = std::string(1, 2);
  EXPECT_FALSE(Http::HeaderUtility::headerValueIsValid(value));
  default_request_headers_.addCopy("illegal_header", value);
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(response->waitForReset());
  EXPECT_FALSE(response->complete());

  // Verify stream error counters are correctly incremented.
  std::string counter_scope = GetParam() == Network::Address::IpVersion::v4
                                  ? "listener.127.0.0.1_0.http3.downstream.tx."
                                  : "listener.[__1]_0.http3.downstream.tx.";
  std::string error_code = "quic_connection_close_error_code_QUIC_HTTP_FRAME_ERROR";
  test_server_->waitForCounter(absl::StrCat(counter_scope, error_code), Eq(1U));
}

TEST_P(QuicHttpIntegrationTest, Http3ClientKeepalive) {
  initialize();

  constexpr uint64_t max_interval_sec = 5 * TIMEOUT_FACTOR;
  constexpr uint64_t initial_interval_sec = 1 * TIMEOUT_FACTOR;
  // Set connection idle network timeout to be a little larger than max interval.
  dynamic_cast<Quic::PersistentQuicInfoImpl&>(*quic_connection_persistent_info_)
      .quic_config_.SetIdleNetworkTimeout(
          quic::QuicTime::Delta::FromSeconds(max_interval_sec + (2 * TIMEOUT_FACTOR)));
  client_quic_options_.mutable_connection_keepalive()->mutable_max_interval()->set_seconds(
      max_interval_sec);
  client_quic_options_.mutable_connection_keepalive()->mutable_initial_interval()->set_seconds(
      initial_interval_sec);
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Wait for 10s * TIMEOUT_FACTOR before sending back response. If keepalive is disabled, the
  // connection would have idle timed out.
  Event::TimerPtr timer(dispatcher_->createTimer([this]() -> void { dispatcher_->exit(); }));
  timer->enableTimer(std::chrono::seconds(10 * TIMEOUT_FACTOR));
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"},
                                                                   {"set-cookie", "foo"},
                                                                   {"set-cookie", "bar"}},
                                   true);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  // First 6 PING frames should be sent every 1s, and the following ones less frequently.
  constexpr uint64_t expected_pings = 9u * TIMEOUT_FACTOR;
  EXPECT_LE(quic_connection_->GetStats().ping_frames_sent, expected_pings);
}

class ReorderingTestWriter : public quic::QuicPacketWriterWrapper {
public:
  quic::WriteResult WritePacket(const char* buffer, size_t buf_len,
                                const quic::QuicIpAddress& self_address,
                                const quic::QuicSocketAddress& peer_address,
                                quic::PerPacketOptions* options,
                                const quic::QuicPacketWriterParams& params) override {
    if (hold_packets_) {
      held_packets_.emplace_back(buffer, buf_len);
      self_address_ = self_address;
      peer_address_ = peer_address;
      return quic::WriteResult(quic::WRITE_STATUS_OK, buf_len);
    }
    return quic::QuicPacketWriterWrapper::WritePacket(buffer, buf_len, self_address, peer_address,
                                                      options, params);
  }

  void flushHeldPackets() {
    for (const auto& packet : held_packets_) {
      quic::QuicPacketWriterWrapper::WritePacket(packet.data(), packet.size(), self_address_,
                                                 peer_address_, nullptr,
                                                 quic::QuicPacketWriterParams());
    }
    held_packets_.clear();
  }

  bool hold_packets_{false};
  std::vector<std::string> held_packets_;
  quic::QuicIpAddress self_address_;
  quic::QuicSocketAddress peer_address_;
};

TEST_P(QuicHttpIntegrationTest, DatagramAfterRequestCompleteUaf) {
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        auto* direct_response = route->mutable_direct_response();
        direct_response->set_status(200);
        direct_response->mutable_body()->set_inline_string("foo");
      });

  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":scheme", "https"},
                                                 {":authority", "example.com"},
                                                 {":path", "/"},
                                                 {"capsule-protocol", "?1"}};

  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto* quic_session = static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  ASSERT_NE(quic_session, nullptr);
  auto* client_connection = static_cast<EnvoyQuicClientConnection*>(quic_session->connection());
  auto real_writer =
      std::make_unique<EnvoyQuicPacketWriter>(std::make_unique<Network::UdpDefaultWriter>(
          client_connection->connectionSocket()->ioHandle()));
  auto* delaying_writer = new ReorderingTestWriter();
  delaying_writer->set_writer(real_writer.release());
  client_connection->SetQuicPacketWriter(delaying_writer, true);

  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);

  // Hold any ACK packets so that the QUIC stream remains alive in Envoy while the Envoy HTTP
  // decoder gets destroyed.
  delaying_writer->hold_packets_ = true;
  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());

  delaying_writer->hold_packets_ = false;
  uint64_t stream_id_to_write = 0;
  std::string payload = "AAAAAAAA";
  size_t slice_length = quic::QuicDataWriter::GetVarInt62Len(stream_id_to_write) + payload.length();
  quiche::QuicheBuffer buffer(quic_session->connection()->helper()->GetStreamSendBufferAllocator(),
                              slice_length);
  quic::QuicDataWriter writer(slice_length, buffer.data());
  writer.WriteVarInt62(stream_id_to_write);
  writer.WriteBytes(payload.data(), payload.length());
  quiche::QuicheMemSlice slice(std::move(buffer));
  quic_session->SendDatagram(std::move(slice));

  Event::TimerPtr timer(dispatcher_->createTimer([this, delaying_writer]() -> void {
    delaying_writer->flushHeldPackets();
    dispatcher_->exit();
  }));
  timer->enableTimer(std::chrono::milliseconds(1));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  cleanupUpstreamAndDownstream();
}

TEST_P(QuicHttpIntegrationTest, Http3ClientKeepaliveDisabled) {
  initialize();

  constexpr uint64_t max_interval_sec = 0;
  constexpr uint64_t initial_interval_sec = 1;
  // Set connection idle network timeout to be a little larger than max interval.
  dynamic_cast<Quic::PersistentQuicInfoImpl&>(*quic_connection_persistent_info_)
      .quic_config_.SetIdleNetworkTimeout(quic::QuicTime::Delta::FromSeconds(5 * TIMEOUT_FACTOR));
  client_quic_options_.mutable_connection_keepalive()->mutable_max_interval()->set_seconds(
      max_interval_sec);
  client_quic_options_.mutable_connection_keepalive()->mutable_initial_interval()->set_seconds(
      initial_interval_sec);
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // As keepalive is disabled, the connection will timeout after 5s.
  EXPECT_TRUE(response->waitForReset());
  EXPECT_EQ(quic_connection_->GetStats().ping_frames_sent, 0u);
}

TEST_P(QuicHttpIntegrationTest, Http3DownstreamKeepalive) {
  constexpr uint64_t max_interval_sec = 5 * TIMEOUT_FACTOR;
  constexpr uint64_t initial_interval_sec = 1 * TIMEOUT_FACTOR;
  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) {
        auto* keepalive_options = hcm.mutable_http3_protocol_options()
                                      ->mutable_quic_protocol_options()
                                      ->mutable_connection_keepalive();
        keepalive_options->mutable_initial_interval()->set_seconds(initial_interval_sec);
        keepalive_options->mutable_max_interval()->set_seconds(max_interval_sec);
      });
  // Set connection idle network timeout to be a little larger than max interval.
  config_helper_.addConfigModifier([=](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_static_resources()
        ->mutable_listeners(0)
        ->mutable_udp_listener_config()
        ->mutable_quic_options()
        ->mutable_idle_timeout()
        ->set_seconds(max_interval_sec + (2 * TIMEOUT_FACTOR));
  });
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Wait for 10s * TIMEOUT_FACTOR before sending back response. If keepalive is disabled, the
  // connection would have idle timed out.
  Event::TimerPtr timer(dispatcher_->createTimer([this]() -> void { dispatcher_->exit(); }));
  timer->enableTimer(std::chrono::seconds(10 * TIMEOUT_FACTOR));
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"},
                                                                   {"set-cookie", "foo"},
                                                                   {"set-cookie", "bar"}},
                                   true);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
}

TEST_P(QuicHttpIntegrationTest, NoStreams) {
  // Tighten the stream idle timeout, as it defaults to 5m
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        hcm.mutable_stream_idle_timeout()->set_seconds(0);
        hcm.mutable_stream_idle_timeout()->set_nanos(400 * 1000 * 1000);
      });

  // Set the fake upstream to start with 0 streams available.
  setUpstreamProtocol(Http::CodecType::HTTP3);
  envoy::config::listener::v3::QuicProtocolOptions options;
  options.mutable_quic_protocol_options()->mutable_max_concurrent_streams()->set_value(0);
  mergeOptions(options);
  initialize();

  // Create the client connection and send a request.
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Make sure the time out closes the stream.
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
}

TEST_P(QuicHttpIntegrationTest, AsyncCertVerificationSucceeds) {
  // Config the client to defer cert validation by 5ms.
  auto custom_validator_config = std::make_unique<envoy::config::core::v3::TypedExtensionConfig>(
      envoy::config::core::v3::TypedExtensionConfig());
  TestUtility::loadFromYaml(TestEnvironment::substitute(R"EOF(
name: "envoy.tls.cert_validator.timed_cert_validator"
typed_config:
  "@type": type.googleapis.com/test.common.config.DummyConfig
  )EOF"),
                            *custom_validator_config);
  ssl_client_option_.setCustomCertValidatorConfig(custom_validator_config.get());
  initialize();
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_TRUE(codec_client_->connected());
}

TEST_P(QuicHttpIntegrationTest, AsyncCertVerificationAfterDisconnect) {
  auto custom_validator_config = std::make_unique<envoy::config::core::v3::TypedExtensionConfig>(
      envoy::config::core::v3::TypedExtensionConfig());
  TestUtility::loadFromYaml(TestEnvironment::substitute(R"EOF(
name: "envoy.tls.cert_validator.timed_cert_validator"
typed_config:
  "@type": type.googleapis.com/test.common.config.DummyConfig
  )EOF"),
                            *custom_validator_config);
  ssl_client_option_.setCustomCertValidatorConfig(custom_validator_config.get());

  initialize();
  Envoy::Ssl::ClientContextSharedPtr client_ssl_ctx = transport_socket_factory_->sslCtx();
  auto& cert_validator = static_cast<Extensions::TransportSockets::Tls::TimedCertValidator&>(
      ContextImplPeer::getMutableCertValidator(
          static_cast<Extensions::TransportSockets::Tls::ClientContextImpl&>(*client_ssl_ctx)));
  // Defer cert validation with a generous timeout so it remains pending until after disconnect.
  cert_validator.updateValidationTimeOutMs(TestUtility::DefaultTimeout);
  cert_validator.setExpectedPeerAddress(fmt::format(
      "{}:{}", Network::Test::getLoopbackAddressUrlString(version_), lookupPort("http")));
  // Once cert validation starts, shorten the handshake timeout so the handshake fails while cert
  // validation is pending.
  cert_validator.setOnValidationStartedCallback([this]() {
    quic::QuicTime::Delta connect_timeout = quic::QuicTime::Delta::FromMilliseconds(1);
    quic_connection_->SetNetworkTimeouts(connect_timeout, connect_timeout);
  });
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_TRUE(codec_client_->disconnected());

  ASSERT_TRUE(cert_validator.validationStarted());
  EXPECT_TRUE(cert_validator.validationPending());
  cert_validator.updateValidationTimeOutMs(std::chrono::milliseconds(0));
  while (cert_validator.validationPending()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
}

TEST_P(QuicHttpIntegrationTest, AsyncCertVerificationAfterTearDown) {
  auto custom_validator_config = std::make_unique<envoy::config::core::v3::TypedExtensionConfig>(
      envoy::config::core::v3::TypedExtensionConfig());
  TestUtility::loadFromYaml(TestEnvironment::substitute(R"EOF(
name: "envoy.tls.cert_validator.timed_cert_validator"
typed_config:
  "@type": type.googleapis.com/test.common.config.DummyConfig
  )EOF"),
                            *custom_validator_config);
  ssl_client_option_.setCustomCertValidatorConfig(custom_validator_config.get());
  initialize();
  Envoy::Ssl::ClientContextSharedPtr client_ssl_ctx = transport_socket_factory_->sslCtx();
  auto& cert_validator = static_cast<Extensions::TransportSockets::Tls::TimedCertValidator&>(
      ContextImplPeer::getMutableCertValidator(
          static_cast<Extensions::TransportSockets::Tls::ClientContextImpl&>(*client_ssl_ctx)));
  // Defer cert validation with a generous timeout so it remains pending until after teardown.
  cert_validator.updateValidationTimeOutMs(TestUtility::DefaultTimeout);
  // Once cert validation starts, shorten the handshake timeout so the handshake fails while cert
  // validation is pending.
  cert_validator.setOnValidationStartedCallback([this]() {
    quic::QuicTime::Delta connect_timeout = quic::QuicTime::Delta::FromMilliseconds(1);
    quic_connection_->SetNetworkTimeouts(connect_timeout, connect_timeout);
  });
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_TRUE(codec_client_->disconnected());

  ASSERT_TRUE(cert_validator.validationStarted());
  EXPECT_TRUE(cert_validator.validationPending());
  codec_client_.reset();
  cert_validator.updateValidationTimeOutMs(std::chrono::milliseconds(0));
  while (cert_validator.validationPending()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
}

TEST_P(QuicHttpIntegrationTest, MultipleNetworkFilters) {
  config_helper_.addNetworkFilter(R"EOF(
      name: envoy.test.test_network_filter
      typed_config:
        "@type": type.googleapis.com/test.integration.filters.TestNetworkFilterConfig
)EOF");
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  test_server_->waitForCounter("test_network_filter.on_new_connection", Eq(1));
  EXPECT_EQ(test_server_->counter("test_network_filter.on_data")->value(), 0);
  codec_client_->close();
}

TEST_P(QuicHttpIntegrationTest, DeferredLogging) {
  useAccessLog(
      "%PROTOCOL%,%ROUNDTRIP_DURATION%,%REQUEST_DURATION%,%RESPONSE_DURATION%,%RESPONSE_"
      "CODE%,%BYTES_RECEIVED%,%ROUTE_NAME%,%VIRTUAL_CLUSTER_NAME%,%RESPONSE_CODE_DETAILS%,%"
      "CONNECTION_TERMINATION_DETAILS%,%START_TIME%,%UPSTREAM_HOST%,%DURATION%,%BYTES_SENT%,%"
      "RESPONSE_FLAGS%,%DOWNSTREAM_LOCAL_ADDRESS%,%UPSTREAM_CLUSTER%,%STREAM_ID%,%DYNAMIC_"
      "METADATA("
      "udp.proxy.session:bytes_sent)%,%REQ(:path)%,%STREAM_INFO_REQ(:path)%");
  initialize();

  // Make a header-only request and delay the response by 1ms to ensure that the ROUNDTRIP_DURATION
  // metric is > 0 if exists.
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  absl::SleepFor(absl::Milliseconds(1));
  waitForNextUpstreamRequest(0, TestUtility::DefaultTimeout);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  RELEASE_ASSERT(response->waitForEndStream(TestUtility::DefaultTimeout), "unexpected timeout");
  codec_client_->close();

  std::string log = waitForAccessLog(access_log_name_);

  std::vector<std::string> metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 21);
  EXPECT_EQ(/* PROTOCOL */ metrics.at(0), "HTTP/3");
  EXPECT_GT(/* ROUNDTRIP_DURATION */ std::stoi(metrics.at(1)), 0);
  EXPECT_GE(/* REQUEST_DURATION */ std::stoi(metrics.at(2)), 0);
  EXPECT_GE(/* RESPONSE_DURATION */ std::stoi(metrics.at(3)), 0);
  EXPECT_EQ(/* RESPONSE_CODE */ metrics.at(4), "200");
  EXPECT_EQ(/* BYTES_RECEIVED */ metrics.at(5), "0");
  // Ensure that request headers from top-level access logger parameter and stream info are
  // consistent.
  EXPECT_EQ(/* request headers */ metrics.at(19), metrics.at(20));
}

TEST_P(QuicHttpIntegrationTest, DeferredLoggingWithBlackholedClient) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.FLAGS_envoy_quiche_reloadable_flag_"
                                    "quic_notify_stream_soon_to_destroy",
                                    "true");
  config_helper_.addRuntimeOverride("envoy.reloadable_features.FLAGS_envoy_quiche_reloadable_flag_"
                                    "quic_notify_ack_listener_earlier",
                                    "true");

  useAccessLog(
      "%PROTOCOL%,%ROUNDTRIP_DURATION%,%REQUEST_DURATION%,%RESPONSE_DURATION%,%RESPONSE_"
      "CODE%,%BYTES_RECEIVED%,%ROUTE_NAME%,%VIRTUAL_CLUSTER_NAME%,%RESPONSE_CODE_DETAILS%,%"
      "CONNECTION_TERMINATION_DETAILS%,%START_TIME%,%UPSTREAM_HOST%,%DURATION%,%BYTES_SENT%,%"
      "RESPONSE_FLAGS%,%DOWNSTREAM_LOCAL_ADDRESS%,%UPSTREAM_CLUSTER%,%STREAM_ID%,%DYNAMIC_"
      "METADATA("
      "udp.proxy.session:bytes_sent)%,%REQ(:path)%,%STREAM_INFO_REQ(:path)%,%DOWNSTREAM_TLS_"
      "CIPHER%");
  initialize();

  // Make a header-only request and delay the response by 1ms to ensure that the ROUNDTRIP_DURATION
  // metric is > 0 if exists.
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  absl::SleepFor(absl::Milliseconds(1));
  waitForNextUpstreamRequest(0, TestUtility::DefaultTimeout);
  upstream_request_->encodeHeaders(default_response_headers_, true);

  // Prevent the client's dispatcher from running by not calling waitForEndStream or closing the
  // client's connection, then wait for server to tear down connection due to too many
  // retransmissions.
  int iterations = 0;
  std::string contents = TestEnvironment::readFileToStringForTest(access_log_name_);
  while (iterations < 20) {
    timeSystem().advanceTimeWait(std::chrono::seconds(1));
    // check for deferred logs from connection teardown.
    contents = TestEnvironment::readFileToStringForTest(access_log_name_);
    if (!contents.empty()) {
      break;
    }
    iterations++;
  }

  std::vector<std::string> entries = absl::StrSplit(contents, '\n', absl::SkipEmpty());
  EXPECT_EQ(entries.size(), 1);
  std::string log = entries[0];

  std::vector<std::string> metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 22);
  EXPECT_EQ(/* PROTOCOL */ metrics.at(0), "HTTP/3");
  EXPECT_EQ(/* ROUNDTRIP_DURATION */ metrics.at(1), "-");
  EXPECT_GE(/* REQUEST_DURATION */ std::stoi(metrics.at(2)), 0);
  EXPECT_GE(/* RESPONSE_DURATION */ std::stoi(metrics.at(3)), 0);
  EXPECT_EQ(/* RESPONSE_CODE */ metrics.at(4), "200");
  EXPECT_EQ(/* BYTES_RECEIVED */ metrics.at(5), "0");
  // Ensure that request headers from top-level access logger parameter and stream info are
  // consistent.
  EXPECT_EQ(/* request headers */ metrics.at(19), metrics.at(20));
  EXPECT_THAT(/* DOWNSTREAM_TLS_CIPHER */ metrics.at(21),
              ::testing::MatchesRegex("TLS_(AES_128_GCM|CHACHA20_POLY1305)_SHA256"));
  codec_client_->close();
}

TEST_P(QuicHttpIntegrationTest, DeferredLoggingWithReset) {
  useAccessLog(
      "%PROTOCOL%,%ROUNDTRIP_DURATION%,%REQUEST_DURATION%,%RESPONSE_DURATION%,%RESPONSE_"
      "CODE%,%BYTES_RECEIVED%,%ROUTE_NAME%,%VIRTUAL_CLUSTER_NAME%,%RESPONSE_CODE_DETAILS%,%"
      "CONNECTION_TERMINATION_DETAILS%,%START_TIME%,%UPSTREAM_HOST%,%DURATION%,%BYTES_SENT%,%"
      "RESPONSE_FLAGS%,%DOWNSTREAM_LOCAL_ADDRESS%,%UPSTREAM_CLUSTER%,%STREAM_ID%,%DYNAMIC_"
      "METADATA("
      "udp.proxy.session:bytes_sent)%,%REQ(:path)%,%STREAM_INFO_REQ(:path)%");
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  codec_client_->close();
  ASSERT_TRUE(response->waitForReset());
  EXPECT_FALSE(response->complete());

  std::string log = waitForAccessLog(access_log_name_);
  std::vector<std::string> metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 21);
  EXPECT_EQ(/* PROTOCOL */ metrics.at(0), "HTTP/3");
  EXPECT_EQ(/* ROUNDTRIP_DURATION */ metrics.at(1), "-");
  EXPECT_GE(/* REQUEST_DURATION */ std::stoi(metrics.at(2)), 0);
  EXPECT_EQ(/* RESPONSE_DURATION */ metrics.at(3), "-");
  EXPECT_EQ(/* RESPONSE_CODE */ metrics.at(4), "0");
  EXPECT_EQ(/* BYTES_RECEIVED */ metrics.at(5), "0");
  EXPECT_EQ(/* request headers */ metrics.at(19), metrics.at(20));
}

TEST_P(QuicHttpIntegrationTest, DeferredLoggingWithQuicReset) {
  useAccessLog(
      "%PROTOCOL%,%ROUNDTRIP_DURATION%,%REQUEST_DURATION%,%RESPONSE_DURATION%,%RESPONSE_"
      "CODE%,%BYTES_RECEIVED%,%ROUTE_NAME%,%VIRTUAL_CLUSTER_NAME%,%RESPONSE_CODE_DETAILS%,%"
      "CONNECTION_TERMINATION_DETAILS%,%START_TIME%,%UPSTREAM_HOST%,%DURATION%,%BYTES_SENT%,%"
      "RESPONSE_FLAGS%,%DOWNSTREAM_LOCAL_ADDRESS%,%UPSTREAM_CLUSTER%,%STREAM_ID%,%DYNAMIC_"
      "METADATA("
      "udp.proxy.session:bytes_sent)%,%REQ(:path)%,%STREAM_INFO_REQ(:path)%");
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // omit required authority header to invoke EnvoyQuicServerStream::onStreamError
  auto encoder_decoder = codec_client_->startRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"}, {":path", "/dynamo/url"}, {":scheme", "http"}});
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(response->waitForReset());
  EXPECT_FALSE(response->complete());

  std::string log = waitForAccessLog(access_log_name_);
  std::vector<std::string> metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 21);
  EXPECT_EQ(/* PROTOCOL */ metrics.at(0), "HTTP/3");
  EXPECT_EQ(/* ROUNDTRIP_DURATION */ metrics.at(1), "-");
  EXPECT_EQ(/* REQUEST_DURATION */ metrics.at(2), "-");
  EXPECT_EQ(/* RESPONSE_DURATION */ metrics.at(3), "-");
  EXPECT_EQ(/* RESPONSE_CODE */ metrics.at(4), "0");
  EXPECT_EQ(/* BYTES_RECEIVED */ metrics.at(5), "0");
  EXPECT_EQ(/* request headers */ metrics.at(19), metrics.at(20));
}

// TODO(RyanTheOptimist): Re-enable after figuring out how to cause this reset.
TEST_P(QuicHttpIntegrationTest, DISABLED_DeferredLoggingWithEnvoyReset) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.FLAGS_envoy_quiche_reloadable_flag_quic_act_upon_invalid_header",
      "false");

  useAccessLog(
      "%PROTOCOL%,%ROUNDTRIP_DURATION%,%REQUEST_DURATION%,%RESPONSE_DURATION%,%RESPONSE_"
      "CODE%,%BYTES_RECEIVED%,%ROUTE_NAME%,%VIRTUAL_CLUSTER_NAME%,%RESPONSE_CODE_DETAILS%,%"
      "CONNECTION_TERMINATION_DETAILS%,%START_TIME%,%UPSTREAM_HOST%,%DURATION%,%BYTES_SENT%,%"
      "RESPONSE_FLAGS%,%DOWNSTREAM_LOCAL_ADDRESS%,%UPSTREAM_CLUSTER%,%STREAM_ID%,%DYNAMIC_"
      "METADATA("
      "udp.proxy.session:bytes_sent)%,%REQ(:path)%,%STREAM_INFO_REQ(:path)%");
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // omit required authority header to invoke EnvoyQuicServerStream::resetStream
  auto encoder_decoder = codec_client_->startRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"}, {":path", "/dynamo/url"}, {":scheme", "http"}});
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(response->waitForEndStream());
  codec_client_->close();
  ASSERT_TRUE(response->complete());

  std::string log = waitForAccessLog(access_log_name_);
  std::vector<std::string> metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 21);
  EXPECT_EQ(/* PROTOCOL */ metrics.at(0), "HTTP/3");
  EXPECT_EQ(/* ROUNDTRIP_DURATION */ metrics.at(1), "-");
  EXPECT_EQ(/* REQUEST_DURATION */ metrics.at(2), "-");
  EXPECT_EQ(/* RESPONSE_DURATION */ metrics.at(3), "-");
  EXPECT_EQ(/* RESPONSE_CODE */ metrics.at(4), "400");
  EXPECT_EQ(/* BYTES_RECEIVED */ metrics.at(5), "0");
  EXPECT_EQ(/* request headers */ metrics.at(19), metrics.at(20));
}

TEST_P(QuicHttpIntegrationTest, DeferredLoggingWithInternalRedirect) {
  useAccessLog(
      "%PROTOCOL%,%ROUNDTRIP_DURATION%,%REQUEST_DURATION%,%RESPONSE_DURATION%,%RESPONSE_"
      "CODE%,%BYTES_RECEIVED%,%ROUTE_NAME%,%VIRTUAL_CLUSTER_NAME%,%RESPONSE_CODE_DETAILS%,%"
      "CONNECTION_TERMINATION_DETAILS%,%START_TIME%,%UPSTREAM_HOST%,%DURATION%,%BYTES_SENT%,%"
      "RESPONSE_FLAGS%,%DOWNSTREAM_LOCAL_ADDRESS%,%UPSTREAM_CLUSTER%,%STREAM_ID%,%DYNAMIC_"
      "METADATA("
      "udp.proxy.session:bytes_sent)%,%REQ(:path)%,%STREAM_INFO_REQ(:path)%,%RESP(test-header)%");
  auto handle = config_helper_.createVirtualHost("handle.internal.redirect");
  handle.mutable_routes(0)->set_name("redirect");
  handle.mutable_routes(0)->mutable_route()->mutable_internal_redirect_policy();
  config_helper_.addVirtualHost(handle);
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  default_request_headers_.setHost("handle.internal.redirect");
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  Http::TestResponseHeaderMapImpl redirect_response{{":status", "302"},
                                                    {"content-length", "0"},
                                                    {"location", "http://authority2/new/url"},
                                                    // Test header added to confirm that response
                                                    // headers are populated for internal redirects
                                                    {"test-header", "test-header-value"}};

  upstream_request_->encodeHeaders(redirect_response, true);
  std::string log = waitForAccessLog(access_log_name_, 0);
  std::vector<std::string> metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 22);
  EXPECT_EQ(/* PROTOCOL */ metrics.at(0), "HTTP/3");
  // no roundtrip duration for internal redirect.
  EXPECT_EQ(/* ROUNDTRIP_DURATION */ metrics.at(1), "-");
  EXPECT_GE(/* REQUEST_DURATION */ std::stoi(metrics.at(2)), 0);
  EXPECT_GE(/* RESPONSE_DURATION */ std::stoi(metrics.at(3)), 0);
  EXPECT_EQ(/* RESPONSE_CODE */ metrics.at(4), "302");
  EXPECT_EQ(/* BYTES_RECEIVED */ metrics.at(5), "0");
  EXPECT_EQ(/* request headers */ metrics.at(19), metrics.at(20));
  EXPECT_EQ(/* RESPONSE_CODE_DETAILS */ metrics.at(8), "internal_redirect");
  EXPECT_EQ(/* RESP(test-header) */ metrics.at(21), "test-header-value");

  waitForNextUpstreamRequest();
  ASSERT(upstream_request_->headers().EnvoyOriginalUrl() != nullptr);
  EXPECT_EQ("http://handle.internal.redirect/test/long/url",
            upstream_request_->headers().getEnvoyOriginalUrlValue());
  EXPECT_EQ("/new/url", upstream_request_->headers().getPathValue());
  EXPECT_EQ("authority2", upstream_request_->headers().getHostValue());

  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_internal_redirect_succeeded_total")
                   ->value());
  // 302 was never returned downstream
  EXPECT_EQ(0, test_server_->counter("http.config_test.downstream_rq_3xx")->value());
  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_rq_2xx")->value());

  log = waitForAccessLog(access_log_name_, 1);
  metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 22);
  EXPECT_EQ(/* PROTOCOL */ metrics.at(0), "HTTP/3");
  // roundtrip duration populated on final log.
  EXPECT_GT(/* ROUNDTRIP_DURATION */ std::stoi(metrics.at(1)), 0);
  EXPECT_GE(/* REQUEST_DURATION */ std::stoi(metrics.at(2)), 0);
  EXPECT_GE(/* RESPONSE_DURATION */ std::stoi(metrics.at(3)), 0);
  EXPECT_EQ(/* RESPONSE_CODE */ metrics.at(4), "200");
  EXPECT_EQ(/* BYTES_RECEIVED */ metrics.at(5), "0");
  EXPECT_EQ(/* request headers */ metrics.at(19), metrics.at(20));
  EXPECT_EQ(/* RESPONSE_CODE_DETAILS */ metrics.at(8), "via_upstream");
  // no test header
  EXPECT_EQ(/* RESP(test-header) */ metrics.at(21), "-");
}

TEST_P(QuicHttpIntegrationTest, DeferredLoggingWithRetransmission) {
  useAccessLog("%BYTES_RETRANSMITTED%,%PACKETS_RETRANSMITTED%");
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0, TestUtility::DefaultTimeout);

  // Temporarily prevent server from writing packets (i.e. to respond to downstream)
  // to simulate packet loss and trigger retransmissions.
  {
    SocketInterfaceSwap socket_swap(downstreamProtocol() == Http::CodecType::HTTP3
                                        ? Network::Socket::Type::Datagram
                                        : Network::Socket::Type::Stream);
    Api::IoErrorPtr ebadf = Network::IoSocketError::getIoSocketEbadfError();
    socket_swap.write_matcher_->setDestinationPort(lookupPort("http"));
    socket_swap.write_matcher_->setWriteOverride(std::move(ebadf));
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    timeSystem().advanceTimeWait(std::chrono::seconds(TIMEOUT_FACTOR));
  }

  ASSERT_TRUE(response->waitForEndStream());
  codec_client_->close();
  ASSERT_TRUE(response->complete());

  // Confirm that retransmissions are logged.
  std::string log = waitForAccessLog(access_log_name_);
  std::vector<std::string> metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 2);
  EXPECT_GT(/* BYTES_RETRANSMITTED */ std::stoi(metrics.at(0)), 0);
  EXPECT_GT(/* PACKETS_RETRANSMITTED */ std::stoi(metrics.at(1)), 0);
  EXPECT_GE(std::stoi(metrics.at(0)), std::stoi(metrics.at(1)));
}

TEST_P(QuicHttpIntegrationTest, InvalidTrailer) {
  initialize();
  // Empty string in trailer key is invalid.
  Http::TestRequestTrailerMapImpl request_trailers{{"", "foo"}};

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "sni.lyft.com"}});
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(*request_encoder_, 1024, false);
  codec_client_->sendTrailers(*request_encoder_, request_trailers);

  // Request fails due to invalid trailer.
  ASSERT_TRUE(response->waitForReset());
  EXPECT_FALSE(response->complete());
}

TEST_P(QuicHttpIntegrationTest, AlpnProtocolMismatch) {
  client_alpn_ = "h3-special";
  initialize();
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_TRUE(codec_client_->disconnected());
  EXPECT_EQ(quic::QUIC_HANDSHAKE_FAILED,
            static_cast<EnvoyQuicClientSession*>(codec_client_->connection())->error());
  EXPECT_THAT(codec_client_->connection()->transportFailureReason(),
              testing::HasSubstr("no application protocol"));
}

TEST_P(QuicHttpIntegrationTest, ConfigureAlpnProtocols) {
  client_alpn_ = "h3-special";

  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ts = bootstrap.mutable_static_resources()
                   ->mutable_listeners(0)
                   ->mutable_filter_chains(0)
                   ->mutable_transport_socket();

    auto quic_transport_socket_config = MessageUtil::anyConvert<
        envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
        *ts->mutable_typed_config());
    auto* common_tls_context =
        quic_transport_socket_config.mutable_downstream_tls_context()->mutable_common_tls_context();
    common_tls_context->add_alpn_protocols("h3");
    common_tls_context->add_alpn_protocols("h3-special");
    std::ignore = ts->mutable_typed_config()->PackFrom(quic_transport_socket_config);
  });
  initialize();
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_EQ(transport_socket_factory_->clientContextConfig()->serverNameIndication(),
            codec_client_->connection()->requestedServerName());
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  codec_client_->close();
}

using TlsParameters = envoy::extensions::transport_sockets::tls::v3::TlsParameters;

// Sets TlsParameters on the downstream TLS context of the QUIC listener's filter chain.
void setQuicFilterChainTlsParams(envoy::config::listener::v3::FilterChain& filter_chain,
                                 const std::function<void(TlsParameters&)>& mutate) {
  auto* ts = filter_chain.mutable_transport_socket();
  auto quic_transport_socket_config = MessageUtil::anyConvert<
      envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
      *ts->mutable_typed_config());
  mutate(*quic_transport_socket_config.mutable_downstream_tls_context()
              ->mutable_common_tls_context()
              ->mutable_tls_params());
  std::ignore = ts->mutable_typed_config()->PackFrom(quic_transport_socket_config);
}

void setQuicListenerEcdhCurves(ConfigHelper& config_helper, std::vector<std::string> curves) {
  config_helper.addConfigModifier([curves](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    setQuicFilterChainTlsParams(
        *bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0),
        [&curves](TlsParameters& params) {
          for (const std::string& curve : curves) {
            params.add_ecdh_curves(curve);
          }
        });
  });
}

// The client offers X25519MLKEM768, X25519, P-256 and P-384, in that order. The listener's
// ecdh_curves order decides the group.
TEST_P(QuicHttpIntegrationTest, ListenerEcdhCurvesOrderP384First) {
  setQuicListenerEcdhCurves(config_helper_, {"P-384", "P-256"});
  useAccessLog("%DOWNSTREAM_TLS_GROUP%");
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_EQ("P-384", waitForAccessLog(access_log_name_));
}

TEST_P(QuicHttpIntegrationTest, ListenerEcdhCurvesOrderP256First) {
  setQuicListenerEcdhCurves(config_helper_, {"P-256", "P-384"});
  useAccessLog("%DOWNSTREAM_TLS_GROUP%");
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_EQ("P-256", waitForAccessLog(access_log_name_));
}

TEST_P(QuicHttpIntegrationTest, ListenerEcdhCurvesOrderOverridesClientPreference) {
  setQuicListenerEcdhCurves(config_helper_, {"X25519", "X25519MLKEM768"});
  useAccessLog("%DOWNSTREAM_TLS_GROUP%");
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_EQ("X25519", waitForAccessLog(access_log_name_));
}

TEST_P(QuicHttpIntegrationTest, ListenerEcdhCurvesOrderPostQuantumFirst) {
  setQuicListenerEcdhCurves(config_helper_, {"X25519MLKEM768", "P-256"});
  useAccessLog("%DOWNSTREAM_TLS_GROUP%");
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_EQ("X25519MLKEM768", waitForAccessLog(access_log_name_));
}

TEST_P(QuicHttpIntegrationTest, ListenerEcdhCurvesIgnoredWithRuntimeGuardOff) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_apply_tls_params", "false");
  setQuicListenerEcdhCurves(config_helper_, {"P-384", "P-256"});
  useAccessLog("%DOWNSTREAM_TLS_GROUP%");
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_EQ("X25519MLKEM768", waitForAccessLog(access_log_name_));
}

// Session ticket support makes the Envoy handshaker run the handshake, which applies them too.
TEST_P(QuicHttpIntegrationTest, ListenerEcdhCurvesAppliedByEnvoyHandshaker) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_session_ticket_support",
                                    "true");
  setQuicListenerEcdhCurves(config_helper_, {"P-384", "P-256"});
  useAccessLog("%DOWNSTREAM_TLS_GROUP%");
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_EQ("P-384", waitForAccessLog(access_log_name_));
}

// With ecdh_curves unset, the listener uses Envoy's default groups, which leave out P-384.
TEST_P(QuicHttpIntegrationTest, DefaultEcdhCurvesRejectP384OnlyClient) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.p384_default_ecdh_curves", "false");
  initialize();
  transport_socket_factory_->getCryptoConfig()->set_preferred_groups({SSL_GROUP_SECP384R1});
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_TRUE(codec_client_->disconnected());
  EXPECT_EQ(quic::QUIC_HANDSHAKE_FAILED,
            static_cast<EnvoyQuicClientSession*>(codec_client_->connection())->error());
}

TEST_P(QuicHttpIntegrationTest, DefaultEcdhCurvesAcceptP384OnlyClient) {
  useAccessLog("%DOWNSTREAM_TLS_GROUP%");
  initialize();
  transport_socket_factory_->getCryptoConfig()->set_preferred_groups({SSL_GROUP_SECP384R1});
  testRouterHeaderOnlyRequestAndResponse();
  EXPECT_EQ("P-384", waitForAccessLog(access_log_name_));
}

TEST_P(QuicHttpIntegrationTest, EcdhCurvesPerFilterChain) {
  useAccessLog("%DOWNSTREAM_TLS_GROUP%");
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    auto* filter_chain_0 = listener->mutable_filter_chains(0);
    auto* filter_chain_1 = listener->mutable_filter_chains()->Add();
    filter_chain_1->MergeFrom(*filter_chain_0);
    filter_chain_0->mutable_filter_chain_match()->add_server_names("www.lyft.com");
    filter_chain_1->mutable_filter_chain_match()->add_server_names("lyft.com");
    setQuicFilterChainTlsParams(*filter_chain_0,
                                [](TlsParameters& params) { params.add_ecdh_curves("P-384"); });
    setQuicFilterChainTlsParams(*filter_chain_1,
                                [](TlsParameters& params) { params.add_ecdh_curves("P-256"); });
  });
  initialize();

  for (const std::string sni : {"www.lyft.com", "lyft.com"}) {
    codec_client_ = makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), sni));
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    codec_client_->close();
  }
  // Both requests are complete, so the second entry may already be in the log when the first is
  // read.
  EXPECT_EQ("P-384", waitForAccessLog(access_log_name_, 0, /*allow_excess_entries=*/true));
  EXPECT_EQ("P-256", waitForAccessLog(access_log_name_, 1));
}

TEST_P(QuicHttpIntegrationTest, ListenerCompliancePolicyApplied) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    setQuicFilterChainTlsParams(
        *bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0),
        [](TlsParameters& params) { params.add_compliance_policies(TlsParameters::FIPS_202205); });
  });
  useAccessLog("%DOWNSTREAM_TLS_VERSION% %DOWNSTREAM_TLS_GROUP% %DOWNSTREAM_TLS_CIPHER%");
  testRouterHeaderOnlyRequestAndResponse();
  // FIPS_202205 limits the groups to P-256 and P-384 and the ciphers to AES-GCM. QUIC stays on
  // TLS 1.3 although the policy allows TLS 1.2.
  EXPECT_THAT(waitForAccessLog(access_log_name_),
              testing::MatchesRegex("TLSv1.3 P-(256|384) TLS_AES_(128_GCM_SHA256|256_GCM_SHA384)"));
}

TEST_P(QuicHttpIntegrationTest, DisableQpack) {
  initialize();

  codec_client_ = makeRawHttp3Connection(makeClientConnection(lookupPort("http")), std::nullopt,
                                         /*wait_for_1rtt_key*/ true, /*disable_qpack*/ true);
  auto headers = default_request_headers_;
  headers.addCopy("cookie", "x;y");
  auto response = codec_client_->makeHeaderOnlyRequest(headers);
  waitForNextUpstreamRequest(0);
  // Cookie crumbling is disabled along with QPACK.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("cookie", "x;y"));
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  codec_client_->close();
}

class QuicInplaceLdsIntegrationTest : public QuicHttpIntegrationTest {
public:
  void inplaceInitialize(bool add_default_filter_chain = false) {
    autonomous_upstream_ = true;
    setUpstreamCount(2);

    config_helper_.addConfigModifier([add_default_filter_chain](
                                         envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* filter_chain_0 =
          bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0);
      *filter_chain_0->mutable_filter_chain_match()->mutable_server_names()->Add() = "www.lyft.com";
      auto* filter_chain_1 = bootstrap.mutable_static_resources()
                                 ->mutable_listeners(0)
                                 ->mutable_filter_chains()
                                 ->Add();
      filter_chain_1->MergeFrom(*filter_chain_0);

      // filter chain 1 route to cluster_1
      *filter_chain_1->mutable_filter_chain_match()->mutable_server_names(0) = "lyft.com";

      filter_chain_0->set_name("filter_chain_0");
      filter_chain_1->set_name("filter_chain_1");

      auto* config_blob = filter_chain_1->mutable_filters(0)->mutable_typed_config();

      ASSERT_TRUE(config_blob->Is<envoy::extensions::filters::network::http_connection_manager::v3::
                                      HttpConnectionManager>());
      auto hcm_config = MessageUtil::anyConvert<
          envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager>(
          *config_blob);
      hcm_config.mutable_route_config()
          ->mutable_virtual_hosts(0)
          ->mutable_routes(0)
          ->mutable_route()
          ->set_cluster("cluster_1");
      std::ignore = config_blob->PackFrom(hcm_config);
      bootstrap.mutable_static_resources()->mutable_clusters()->Add()->MergeFrom(
          *bootstrap.mutable_static_resources()->mutable_clusters(0));
      bootstrap.mutable_static_resources()->mutable_clusters(1)->set_name("cluster_1");

      if (add_default_filter_chain) {
        auto default_filter_chain = bootstrap.mutable_static_resources()
                                        ->mutable_listeners(0)
                                        ->mutable_default_filter_chain();
        default_filter_chain->MergeFrom(*filter_chain_0);
        default_filter_chain->set_name("filter_chain_default");
      }
    });

    QuicHttpIntegrationTest::initialize();
  }

  // Waits for the workers to apply `in_place_updates` in place updates and for the filter chains
  // they replaced to finish draining. The main thread starts the drain before it counts any worker
  // acknowledging the update, so the drain gauge has already risen once the counter reaches the
  // target. Waiting for the gauge itself to rise can miss its drain_time_ window.
  void waitForInplaceUpdateDrained(uint32_t in_place_updates) {
    test_server_->waitForCounter("listener_manager.listener_in_place_updated",
                                 Ge(in_place_updates));
    const uint32_t listener_creations = 1 + in_place_updates;
    test_server_->waitForCounter("listener_manager.listener_create_success",
                                 Ge(listener_creations * concurrency_));
    test_server_->waitForGauge("listener_manager.total_filter_chains_draining", Eq(0));
  }

  void makeRequestAndWaitForResponse(IntegrationCodecClient& codec_client) {
    IntegrationStreamDecoderPtr response =
        codec_client.makeHeaderOnlyRequest(default_request_headers_);

    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
    EXPECT_FALSE(codec_client.sawGoAway());
  }
};

INSTANTIATE_TEST_SUITE_P(QuicHttpIntegrationTests, QuicInplaceLdsIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(QuicInplaceLdsIntegrationTest, CertCompressionUpdateReplacesListener) {
  configureTlsOptions(false, false);
  inplaceInitialize(true);

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert zlib compression successful"},
                                  {"trace", "Cert zlib decompression successful"}}),
      {
        auto client =
            makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"));
        makeRequestAndWaitForResponse(*client);
        client->close();
      });

  const auto in_place_updates =
      test_server_->counter("listener_manager.listener_in_place_updated")->value();
  const auto listener_creations =
      test_server_->counter("listener_manager.listener_create_success")->value();
  ConfigHelper updated_config(version_, config_helper_.bootstrap());
  envoy::extensions::transport_sockets::tls::v3::CertificateCompression compression;
  compression.mutable_zlib()->set_value(false);
  configureCertificateCompression(compression, &updated_config);
  updated_config.setLds("1");
  test_server_->waitForCounter("listener_manager.listener_create_success",
                               Ge(listener_creations + concurrency_));
  EXPECT_EQ(in_place_updates,
            test_server_->counter("listener_manager.listener_in_place_updated")->value());

  EXPECT_LOG_NOT_CONTAINS("trace", "compression successful", {
    auto client = makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "lyft.com"));
    makeRequestAndWaitForResponse(*client);
    client->close();
  });
}

TEST_P(QuicInplaceLdsIntegrationTest, CertCompressionRuntimeUpdateReplacesListener) {
  configureTlsOptions(false, false);
  config_helper_.addRuntimeOverride("envoy.reloadable_features.tls_certificate_compression_brotli",
                                    "true");
  envoy::extensions::transport_sockets::tls::v3::CertificateCompression compression;
  compression.mutable_brotli()->set_value(true);
  ssl_client_option_.setCertificateCompression(compression);
  inplaceInitialize(true);

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert brotli compression successful"},
                                  {"trace", "Cert brotli decompression successful"}}),
      {
        auto client =
            makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"));
        makeRequestAndWaitForResponse(*client);
        client->close();
      });

  const auto runtime_response = IntegrationUtil::makeSingleRequest(
      lookupPort("admin"), "POST",
      "/runtime_modify?envoy.reloadable_features.tls_certificate_compression_brotli=false", "",
      Http::CodecType::HTTP1, version_);
  ASSERT_TRUE(runtime_response->complete());
  ASSERT_EQ("200", runtime_response->headers().getStatusValue());

  const auto in_place_updates =
      test_server_->counter("listener_manager.listener_in_place_updated")->value();
  const auto listener_creations =
      test_server_->counter("listener_manager.listener_create_success")->value();
  ConfigHelper updated_config(version_, config_helper_.bootstrap());
  compression.mutable_brotli()->set_value(false);
  configureCertificateCompression(compression, &updated_config);
  updated_config.setLds("1");
  test_server_->waitForCounter("listener_manager.listener_create_success",
                               Ge(listener_creations + concurrency_));
  EXPECT_EQ(in_place_updates,
            test_server_->counter("listener_manager.listener_in_place_updated")->value());

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert zlib compression successful"},
                                  {"trace", "Cert zlib decompression successful"}}),
      {
        auto client =
            makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "lyft.com"));
        makeRequestAndWaitForResponse(*client);
        client->close();
      });
}

TEST_P(QuicInplaceLdsIntegrationTest, CertCompressionFilterChainsDisagree) {
  inplaceInitialize(true);
  uint32_t rejected_updates = 0;
  for (const auto wrapper : {QuicTransportConfigWrapper::None, QuicTransportConfigWrapper::Xds,
                             QuicTransportConfigWrapper::Udpa}) {
    for (const bool update_default : {false, true}) {
      ConfigHelper updated_config(version_, config_helper_.bootstrap());
      updated_config.addConfigModifier(
          [update_default, wrapper](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
            auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
            auto* filter_chain = update_default ? listener->mutable_default_filter_chain()
                                                : listener->mutable_filter_chains(1);
            auto* transport_socket = filter_chain->mutable_transport_socket();
            auto quic_config = MessageUtil::anyConvert<
                envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
                transport_socket->typed_config());
            quic_config.mutable_downstream_tls_context()
                ->mutable_common_tls_context()
                ->mutable_certificate_compression()
                ->mutable_zlib()
                ->set_value(false);
            std::ignore = transport_socket->mutable_typed_config()->PackFrom(quic_config);
            wrapQuicTransportSocketConfig(*filter_chain, wrapper);
          });
      updated_config.setLds(absl::StrCat(++rejected_updates));
      test_server_->waitForCounter("listener_manager.lds.update_rejected", Ge(rejected_updates));
    }
  }
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert zlib compression successful"},
                                  {"trace", "Cert zlib decompression successful"}}),
      {
        auto client =
            makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "lyft.com"));
        makeRequestAndWaitForResponse(*client);
        client->close();
      });
}

TEST_P(QuicInplaceLdsIntegrationTest, ReloadConfigUpdateNonDefaultFilterChain) {
  inplaceInitialize(/*add_default_filter_chain=*/false);

  auto codec_client_0 =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"));
  auto codec_client_1 =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "lyft.com"));

  // Remove filter_chain_1.
  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  new_config_helper.addConfigModifier(
      [&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
        listener->mutable_filter_chains()->RemoveLast();
      });

  new_config_helper.setLds("1");
  waitForInplaceUpdateDrained(1);
  makeRequestAndWaitForResponse(*codec_client_0);
  EXPECT_TRUE(codec_client_1->sawGoAway());
  codec_client_1->close();

  auto codec_client_2 =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"));
  makeRequestAndWaitForResponse(*codec_client_2);
  codec_client_2->close();

  // Update filter chain again to add back filter_chain_1.
  config_helper_.setLds("1");
  test_server_->waitForCounter("listener_manager.listener_in_place_updated", Ge(2));
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(3));

  auto codec_client_3 =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "lyft.com"));
  makeRequestAndWaitForResponse(*codec_client_3);
  makeRequestAndWaitForResponse(*codec_client_0);
  codec_client_0->close();
  codec_client_3->close();
}

// Verify that the connection received GO_AWAY after its filter chain gets deleted during the
// listener update.
TEST_P(QuicInplaceLdsIntegrationTest, ReloadConfigUpdateDefaultFilterChain) {
  inplaceInitialize(/*add_default_filter_chain=*/true);

  auto codec_client_0 =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"));

  // Remove filter_chain_1.
  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  new_config_helper.addConfigModifier(
      [&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
        listener->mutable_filter_chains()->RemoveLast();
      });

  new_config_helper.setLds("1");
  waitForInplaceUpdateDrained(1);
  // This connection should pick up the default filter chain.
  auto codec_client_default =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "lyft.com"));
  makeRequestAndWaitForResponse(*codec_client_default);
  makeRequestAndWaitForResponse(*codec_client_0);

  // Modify the default filter chain.
  ConfigHelper new_config_helper1(version_, new_config_helper.bootstrap());
  new_config_helper1.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap)
                                           -> void {
    auto default_filter_chain =
        bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_default_filter_chain();
    default_filter_chain->set_name("default_filter_chain_v3");
  });

  new_config_helper1.setLds("1");
  waitForInplaceUpdateDrained(2);

  makeRequestAndWaitForResponse(*codec_client_0);
  EXPECT_TRUE(codec_client_default->sawGoAway());
  codec_client_default->close();

  // This connection should pick up the new default filter chain.
  auto codec_client_1 =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "lyft.com"));
  makeRequestAndWaitForResponse(*codec_client_1);

  // Remove the default filter chain.
  ConfigHelper new_config_helper2(version_, config_helper_.bootstrap());
  new_config_helper2.addConfigModifier(
      [&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
        listener->clear_default_filter_chain();
      });

  new_config_helper2.setLds("1");
  waitForInplaceUpdateDrained(3);

  makeRequestAndWaitForResponse(*codec_client_0);
  codec_client_0->close();
  EXPECT_TRUE(codec_client_1->sawGoAway());
  codec_client_1->close();
}

TEST_P(QuicInplaceLdsIntegrationTest, EnableAndDisableEarlyData) {
  configureTlsOptions(/*early_data_enabled=*/true, /*resumption_enabled=*/true);
  inplaceInitialize(/*add_default_filter_chain=*/false);

  auto codec_client_0 = makeRawHttp3Connection(
      makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"), std::nullopt,
      /*wait_for_1rtt_key*/ true);
  makeRequestAndWaitForResponse(*codec_client_0);
  codec_client_0->close();

  // Modify 1st transport socket factory to disable early data.
  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  configureTlsOptions(/*early_data_enabled=*/false, /*resumption_enabled=*/false,
                      &new_config_helper);

  new_config_helper.setLds("1");
  waitForInplaceUpdateDrained(1);
  // The 2nd connection should try to do 0-RTT but get rejected and QUICHE will transparently retry
  // the request after handshake completes.
  auto codec_client_2 = makeRawHttp3Connection(
      makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"), std::nullopt,
      /*wait_for_1rtt_key*/ false);
  makeRequestAndWaitForResponse(*codec_client_2);

  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_2->connection());
  EXPECT_FALSE(quic_session->EarlyDataAccepted());
  codec_client_2->close();
}

TEST_P(QuicInplaceLdsIntegrationTest, EnableAndDisableResumption) {
  configureTlsOptions(/*early_data_enabled=*/true, /*resumption_enabled=*/true);
  inplaceInitialize(/*add_default_filter_chain=*/false);

  auto codec_client_0 = makeRawHttp3Connection(
      makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"), std::nullopt,
      /*wait_for_1rtt_key*/ true);
  makeRequestAndWaitForResponse(*codec_client_0);
  codec_client_0->close();

  // Modify 1st transport socket factory to disable resumption.
  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  configureTlsOptions(/*early_data_enabled=*/false, /*resumption_enabled=*/false,
                      &new_config_helper);

  new_config_helper.setLds("1");
  waitForInplaceUpdateDrained(1);

  auto codec_client_2 = makeRawHttp3Connection(
      makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"), std::nullopt,
      /*wait_for_1rtt_key*/ true);
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_2->connection());
  EXPECT_FALSE(quic_session->IsResumption());
  makeRequestAndWaitForResponse(*codec_client_2);
  codec_client_2->close();
}

TEST_P(QuicInplaceLdsIntegrationTest, StatelessResetOldConnection) {
  inplaceInitialize(/*add_default_filter_chain=*/false);

  auto codec_client0 =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"));
  makeRequestAndWaitForResponse(*codec_client0);
  // Make the next connection use the same connection ID.
  designated_connection_ids_.push_back(quic_connection_->connection_id());
  codec_client0->close();
  if (version_ == Network::Address::IpVersion::v4) {
    test_server_->waitForGauge("listener.127.0.0.1_0.downstream_cx_active", Eq(0u));
  } else {
    test_server_->waitForGauge("listener.[__1]_0.downstream_cx_active", Eq(0u));
  }

  // This new connection would be reset.
  auto codec_client1 =
      makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_TRUE(codec_client1->disconnected());

  quic::QuicErrorCode error =
      static_cast<EnvoyQuicClientSession*>(codec_client1->connection())->error();
  EXPECT_TRUE(error == quic::QUIC_NETWORK_IDLE_TIMEOUT || error == quic::QUIC_HANDSHAKE_TIMEOUT);
  if (version_ == Network::Address::IpVersion::v4) {
    test_server_->waitForCounter(
        "listener.127.0.0.1_0.quic.dispatcher.stateless_reset_packets_sent", Ge(1u));
  } else {
    test_server_->waitForCounter("listener.[__1]_0.quic.dispatcher.stateless_reset_packets_sent",
                                 Ge(1u));
  }
}

// A handshake paused at HelloRetryRequest fails cleanly if an in-place LDS update routes its SNI to
// a filter chain whose SDS certificate is not ready before the second ClientHello arrives.
TEST_P(QuicInplaceLdsIntegrationTest, HelloRetryRequestThenUnreadySdsFilterChain) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_apply_tls_params", "true");
  // Restrict the listener to P-384 so the client's first ClientHello (which does not carry a P-384
  // key share) triggers a HelloRetryRequest, separating GetCertChain() from signPayload().
  setQuicListenerEcdhCurves(config_helper_, {"P-384"});
  inplaceInitialize(/*add_default_filter_chain=*/true);

  std::string selected_counter_name;
  for (const Stats::CounterSharedPtr& counter : test_server_->counters()) {
    if (absl::StrContains(counter->name(), "ssl.certificate.") &&
        absl::EndsWith(counter->name(), ".selected")) {
      selected_counter_name = counter->name();
      break;
    }
  }
  ASSERT_FALSE(selected_counter_name.empty());

  // Send the first ClientHello for api.lyft.com (matched by filter_chain_default) without running
  // the client dispatcher, so the client holds off on reading the HelloRetryRequest and sending the
  // second ClientHello until after the LDS update lands.
  auto parked_client = makeRawHttp3Connection(
      makeClientConnectionWithHost(lookupPort("http"), "api.lyft.com"), std::nullopt,
      /*wait_for_1rtt_key=*/false);
  ASSERT_FALSE(parked_client->disconnected());
  test_server_->waitForCounter(selected_counter_name, Eq(1u));

  // Add a more specific filter chain for api.lyft.com backed by an empty SDS file so warming
  // finishes immediately with no SSL context loaded.
  const std::string empty_sds_path =
      TestEnvironment::writeStringToFileForTest("empty_quic_sds.yaml", "resources: []\n");
  ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
  new_config_helper.addConfigModifier(
      [&empty_sds_path](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
        auto* api_chain = listener->mutable_filter_chains()->Add();
        api_chain->MergeFrom(listener->filter_chains(0));
        api_chain->set_name("filter_chain_api");
        api_chain->mutable_filter_chain_match()->clear_server_names();
        api_chain->mutable_filter_chain_match()->add_server_names("api.lyft.com");

        auto* ts = api_chain->mutable_transport_socket();
        auto quic_transport = MessageUtil::anyConvert<
            envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
            *ts->mutable_typed_config());
        auto* common_tls =
            quic_transport.mutable_downstream_tls_context()->mutable_common_tls_context();
        common_tls->clear_tls_certificates();
        auto* sds_secret = common_tls->add_tls_certificate_sds_secret_configs();
        sds_secret->set_name("api_lyft_com_cert");
        auto* sds_config = sds_secret->mutable_sds_config();
        sds_config->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
        sds_config->mutable_path_config_source()->set_path(empty_sds_path);
        std::ignore = ts->mutable_typed_config()->PackFrom(quic_transport);
      });
  new_config_helper.setLds("1");
  test_server_->waitForCounter("listener_manager.listener_in_place_updated", Ge(1u));
  test_server_->waitForCounter("listener_manager.listener_create_success", Ge(2u * concurrency_));

  // Resume the client dispatcher so it sends the second ClientHello; signing must fail cleanly.
  ASSERT_TRUE(parked_client->waitForDisconnect());
  EXPECT_EQ(quic::QUIC_HANDSHAKE_FAILED,
            static_cast<EnvoyQuicClientSession*>(parked_client->connection())->error());
  EXPECT_THAT(parked_client->connection()->transportFailureReason(),
              testing::HasSubstr("PRIVATE_KEY_OPERATION_FAILED"));
  test_server_->waitForCounter(listenerStatPrefix("quic_server_transport_socket_factory."
                                                  "downstream_context_secrets_not_ready"),
                               Eq(1u));

  // Unaffected filter chains keep serving traffic.
  auto healthy_client =
      makeHttpConnection(makeClientConnectionWithHost(lookupPort("http"), "www.lyft.com"));
  makeRequestAndWaitForResponse(*healthy_client);
  healthy_client->close();
}

TEST_P(QuicHttpIntegrationSPATest, UsesPreferredAddress) {
  if (!addressIsBindable("127.0.0.2")) {
    GTEST_SKIP() << "127.0.0.2 is not bindable on a local interface, add an alias. "
                    "Run `sudo ifconfig lo0 alias 127.0.0.2`) on macOS.";
  }

  autonomous_upstream_ = true;
  config_helper_.addConfigModifier(
      [=, this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listen_address = bootstrap.mutable_static_resources()
                                   ->mutable_listeners(0)
                                   ->mutable_address()
                                   ->mutable_socket_address();
        // Change listening address to Any.
        listen_address->set_address(version_ == Network::Address::IpVersion::v4 ? "0.0.0.0" : "::");
        auto* preferred_address_config = bootstrap.mutable_static_resources()
                                             ->mutable_listeners(0)
                                             ->mutable_udp_listener_config()
                                             ->mutable_quic_options()
                                             ->mutable_server_preferred_address_config();
        // Configure a loopback interface as the server's preferred address.
        preferred_address_config->set_name("quic.server_preferred_address.fixed");
        envoy::extensions::quic::server_preferred_address::v3::FixedServerPreferredAddressConfig
            server_preferred_address;
        server_preferred_address.set_ipv4_address("127.0.0.2");
        server_preferred_address.set_ipv6_address("::2");
        std::ignore =
            preferred_address_config->mutable_typed_config()->PackFrom(server_preferred_address);

        // Configure a test listener filter which is incompatible with any server preferred
        // addresses but with any matcher, which effectively disables the filter.
        auto* listener_filter =
            bootstrap.mutable_static_resources()->mutable_listeners(0)->add_listener_filters();
        listener_filter->set_name("dumb_filter");
        auto configuration = test::integration::filters::TestQuicListenerFilterConfig();
        configuration.set_added_value("foo");
        configuration.set_allow_server_migration(false);
        configuration.set_allow_client_migration(false);
        std::ignore = listener_filter->mutable_typed_config()->PackFrom(configuration);
        listener_filter->mutable_filter_disabled()->set_any_match(true);
      });

  initialize();
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_send_server_preferred_address_to_all_clients")) {
    quic::QuicTagVector connection_options{quic::kSPAD};
    dynamic_cast<Quic::PersistentQuicInfoImpl&>(*quic_connection_persistent_info_)
        .quic_config_.SetConnectionOptionsToSend(connection_options);
  }
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_EQ(Network::Test::getLoopbackAddressString(version_),
            quic_connection_->peer_address().host().ToString());
  ASSERT_TRUE((version_ == Network::Address::IpVersion::v4 &&
               quic_session->received_ipv4_alternate_server_address().has_value()) ||
              (version_ == Network::Address::IpVersion::v6 &&
               quic_session->received_ipv6_alternate_server_address().has_value()));
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());
  EXPECT_TRUE(quic_connection_->IsValidatingServerPreferredAddress());
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},
      {":path", "/test/long/url"},
      {":authority", "sni.lyft.com"},
      {":scheme", "http"},
      {AutonomousStream::RESPONSE_SIZE_BYTES, std::to_string(1024 * 1024)}};
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());

  if (version_ == Network::Address::IpVersion::v4) {
    // Most v6 platform doesn't support two loopback interfaces.
    EXPECT_EQ("127.0.0.2", quic_connection_->peer_address().host().ToString());
    EXPECT_EQ("127.0.0.1", quic_connection_->self_address().host().ToString());
    test_server_->waitForCounter(
        "listener.0.0.0.0_0.quic.connection.num_packets_rx_on_preferred_address", Ge(2u));
  }
}

TEST_P(QuicHttpIntegrationSPATest, UsesPreferredAddressDNAT) {
  if (!addressIsBindable("127.0.0.2")) {
    GTEST_SKIP() << "127.0.0.2 is not bindable on a local interface, add an alias. "
                    "Run `sudo ifconfig lo0 alias 127.0.0.2`) on macOS.";
  }

  autonomous_upstream_ = true;
  config_helper_.addConfigModifier(
      [=, this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listen_address = bootstrap.mutable_static_resources()
                                   ->mutable_listeners(0)
                                   ->mutable_address()
                                   ->mutable_socket_address();
        // Change listening address to Any.
        listen_address->set_address(Network::Test::getAnyAddressString(version_));
        auto* preferred_address_config = bootstrap.mutable_static_resources()
                                             ->mutable_listeners(0)
                                             ->mutable_udp_listener_config()
                                             ->mutable_quic_options()
                                             ->mutable_server_preferred_address_config();

        // Configure a loopback interface as the server's preferred address.
        preferred_address_config->set_name("quic.server_preferred_address.fixed");
        envoy::extensions::quic::server_preferred_address::v3::FixedServerPreferredAddressConfig
            server_preferred_address;
        server_preferred_address.mutable_ipv4_config()->mutable_address()->set_address("1.2.3.4");
        server_preferred_address.mutable_ipv4_config()->mutable_address()->set_port_value(12345);
        server_preferred_address.mutable_ipv4_config()->mutable_dnat_address()->set_address(
            "127.0.0.2");
        server_preferred_address.mutable_ipv4_config()->mutable_dnat_address()->set_port_value(0);

        server_preferred_address.mutable_ipv6_config()->mutable_address()->set_address("::1");
        server_preferred_address.mutable_ipv6_config()->mutable_address()->set_port_value(12345);
        server_preferred_address.mutable_ipv6_config()->mutable_dnat_address()->set_address("::2");
        server_preferred_address.mutable_ipv6_config()->mutable_dnat_address()->set_port_value(0);
        std::ignore =
            preferred_address_config->mutable_typed_config()->PackFrom(server_preferred_address);

        // Configure a test listener filter which is incompatible with any server preferred
        // addresses but with any matcher, which effectively disables the filter.
        auto* listener_filter =
            bootstrap.mutable_static_resources()->mutable_listeners(0)->add_listener_filters();
        listener_filter->set_name("dumb_filter");
        auto configuration = test::integration::filters::TestQuicListenerFilterConfig();
        configuration.set_added_value("foo");
        configuration.set_allow_server_migration(false);
        configuration.set_allow_client_migration(false);
        std::ignore = listener_filter->mutable_typed_config()->PackFrom(configuration);
        listener_filter->mutable_filter_disabled()->set_any_match(true);
      });

  // Do socket swap before initialization to avoid races.
  SocketInterfaceSwap socket_swap(Network::Socket::Type::Datagram);

  initialize();
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_send_server_preferred_address_to_all_clients")) {
    quic::QuicTagVector connection_options{quic::kSPAD};
    dynamic_cast<Quic::PersistentQuicInfoImpl&>(*quic_connection_persistent_info_)
        .quic_config_.SetConnectionOptionsToSend(connection_options);
  }
  auto listener_port = lookupPort("http");

  // Setup DNAT for 1.2.3.4:12345-->127.0.0.2:listener_port
  socket_swap.write_matcher_->setDnat(
      Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 12345),
      Network::Utility::parseInternetAddressNoThrow("127.0.0.2", listener_port));

  codec_client_ = makeHttpConnection(makeClientConnection(listener_port));
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_EQ(Network::Test::getLoopbackAddressString(version_),
            quic_connection_->peer_address().host().ToString());
  ASSERT_TRUE((version_ == Network::Address::IpVersion::v4 &&
               quic_session->received_ipv4_alternate_server_address().has_value()) ||
              (version_ == Network::Address::IpVersion::v6 &&
               quic_session->received_ipv6_alternate_server_address().has_value()));
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());
  EXPECT_TRUE(quic_connection_->IsValidatingServerPreferredAddress());
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},
      {":path", "/test/long/url"},
      {":authority", "sni.lyft.com"},
      {":scheme", "http"},
      {AutonomousStream::RESPONSE_SIZE_BYTES, std::to_string(1024 * 1024)}};
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());

  if (version_ == Network::Address::IpVersion::v4) {
    // Most v6 platform doesn't support two loopback interfaces.
    EXPECT_EQ("1.2.3.4", quic_connection_->peer_address().host().ToString());
    test_server_->waitForCounter(
        "listener.0.0.0.0_0.quic.connection.num_packets_rx_on_preferred_address", Ge(2u));
  }

  // Close connections before `SocketInterfaceSwap` goes out of scope to ensure packets aren't
  // processed while it is being swapped back.
  cleanupUpstreamAndDownstream();
}

TEST_P(QuicHttpIntegrationSPATest, PreferredAddressRuntimeFlag) {
  if (Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_send_server_preferred_address_to_all_clients")) {
    return;
  }
  autonomous_upstream_ = true;
  config_helper_.addConfigModifier(
      [=, this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listen_address = bootstrap.mutable_static_resources()
                                   ->mutable_listeners(0)
                                   ->mutable_address()
                                   ->mutable_socket_address();
        // Change listening address to Any.
        listen_address->set_address(version_ == Network::Address::IpVersion::v4 ? "0.0.0.0" : "::");
        auto* preferred_address_config = bootstrap.mutable_static_resources()
                                             ->mutable_listeners(0)
                                             ->mutable_udp_listener_config()
                                             ->mutable_quic_options()
                                             ->mutable_server_preferred_address_config();
        // Configure a loopback interface as the server's preferred address.
        preferred_address_config->set_name("quic.server_preferred_address.fixed");
        envoy::extensions::quic::server_preferred_address::v3::FixedServerPreferredAddressConfig
            server_preferred_address;
        server_preferred_address.set_ipv4_address("127.0.0.2");
        server_preferred_address.set_ipv6_address("::2");
        std::ignore =
            preferred_address_config->mutable_typed_config()->PackFrom(server_preferred_address);

        // Configure a test listener filter which is incompatible with any server preferred
        // addresses but with any matcher, which effectively disables the filter.
        auto* listener_filter =
            bootstrap.mutable_static_resources()->mutable_listeners(0)->add_listener_filters();
        listener_filter->set_name("dumb_filter");
        auto configuration = test::integration::filters::TestQuicListenerFilterConfig();
        configuration.set_added_value("foo");
        configuration.set_allow_server_migration(false);
        configuration.set_allow_client_migration(false);
        std::ignore = listener_filter->mutable_typed_config()->PackFrom(configuration);
        listener_filter->mutable_filter_disabled()->set_any_match(true);
      });

  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_EQ(Network::Test::getLoopbackAddressString(version_),
            quic_connection_->peer_address().host().ToString());
  EXPECT_TRUE(!quic_session->received_ipv4_alternate_server_address().has_value() &&
              !quic_session->received_ipv6_alternate_server_address().has_value());
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());
  EXPECT_FALSE(quic_connection_->IsValidatingServerPreferredAddress());
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},
      {":path", "/test/long/url"},
      {":authority", "sni.lyft.com"},
      {":scheme", "http"},
      {AutonomousStream::RESPONSE_SIZE_BYTES, std::to_string(1024 * 1024)}};
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
}

TEST_P(QuicHttpIntegrationSPATest, UsesPreferredAddressDualStack) {
  if (!addressIsBindable("127.0.0.2")) {
    GTEST_SKIP() << "127.0.0.2 is not bindable on a local interface, add an alias. "
                    "Run `sudo ifconfig lo0 alias 127.0.0.2`) on macOS.";
  }

  if (!(TestEnvironment::shouldRunTestForIpVersion(Network::Address::IpVersion::v6) &&
        version_ == Network::Address::IpVersion::v4)) {
    return;
  }
  // Only run this test with a v4 client if the test environment supports dual stack socket.
  autonomous_upstream_ = true;
  config_helper_.addConfigModifier([=](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* listen_address = bootstrap.mutable_static_resources()
                               ->mutable_listeners(0)
                               ->mutable_address()
                               ->mutable_socket_address();
    // Change listening address to Any. As long as the test environment support IPv6 use [::] as
    // listening address.
    listen_address->set_address("::");
    listen_address->set_ipv4_compat(true);
    auto* preferred_address_config = bootstrap.mutable_static_resources()
                                         ->mutable_listeners(0)
                                         ->mutable_udp_listener_config()
                                         ->mutable_quic_options()
                                         ->mutable_server_preferred_address_config();
    // Configure a loopback interface as the server's preferred address.
    preferred_address_config->set_name("quic.server_preferred_address.fixed");
    envoy::extensions::quic::server_preferred_address::v3::FixedServerPreferredAddressConfig
        server_preferred_address;
    server_preferred_address.set_ipv4_address("127.0.0.2");
    std::ignore =
        preferred_address_config->mutable_typed_config()->PackFrom(server_preferred_address);
  });

  initialize();
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_send_server_preferred_address_to_all_clients")) {
    quic::QuicTagVector connection_options{quic::kSPAD};
    dynamic_cast<Quic::PersistentQuicInfoImpl&>(*quic_connection_persistent_info_)
        .quic_config_.SetConnectionOptionsToSend(connection_options);
  }

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_EQ(Network::Test::getLoopbackAddressString(version_),
            quic_connection_->peer_address().host().ToString());
  ASSERT_TRUE(quic_session->received_ipv4_alternate_server_address().has_value());
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());
  EXPECT_TRUE(quic_connection_->IsValidatingServerPreferredAddress());
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},
      {":path", "/test/long/url"},
      {":authority", "sni.lyft.com"},
      {":scheme", "http"},
      {AutonomousStream::RESPONSE_SIZE_BYTES, std::to_string(1024 * 1024)}};
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());

  EXPECT_EQ("127.0.0.2", quic_connection_->peer_address().host().ToString());
  test_server_->waitForCounter(
      "listener.[__]_0.quic.connection.num_packets_rx_on_preferred_address", Ge(2u));
}

TEST_P(QuicHttpIntegrationTest, PreferredAddressDroppedByIncompatibleListenerFilter) {
  autonomous_upstream_ = true;
  useAccessLog(fmt::format("%RESPONSE_CODE% %FILTER_STATE({})%",
                           TestQuicListenerFilter::TestStringFilterState::key()));
  config_helper_.addConfigModifier(
      [=, this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
        auto* listen_address = bootstrap.mutable_static_resources()
                                   ->mutable_listeners(0)
                                   ->mutable_address()
                                   ->mutable_socket_address();
        // Change listening address to Any.
        listen_address->set_address(version_ == Network::Address::IpVersion::v4 ? "0.0.0.0" : "::");
        auto* preferred_address_config = bootstrap.mutable_static_resources()
                                             ->mutable_listeners(0)
                                             ->mutable_udp_listener_config()
                                             ->mutable_quic_options()
                                             ->mutable_server_preferred_address_config();
        // Configure a loopback interface as the server's preferred address.
        preferred_address_config->set_name("quic.server_preferred_address.fixed");
        envoy::extensions::quic::server_preferred_address::v3::FixedServerPreferredAddressConfig
            server_preferred_address;
        server_preferred_address.set_ipv4_address("127.0.0.2");
        server_preferred_address.set_ipv6_address("::2");
        std::ignore =
            preferred_address_config->mutable_typed_config()->PackFrom(server_preferred_address);

        // Configure a test listener filter which is incompatible with any server preferred
        // addresses.
        auto* listener_filter =
            bootstrap.mutable_static_resources()->mutable_listeners(0)->add_listener_filters();
        listener_filter->set_name("dumb_filter");
        auto configuration = test::integration::filters::TestQuicListenerFilterConfig();
        configuration.set_added_value("foo");
        configuration.set_allow_server_migration(false);
        configuration.set_allow_client_migration(false);
        std::ignore = listener_filter->mutable_typed_config()->PackFrom(configuration);
      });

  initialize();
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.quic_send_server_preferred_address_to_all_clients")) {
    quic::QuicTagVector connection_options{quic::kSPAD};
    dynamic_cast<Quic::PersistentQuicInfoImpl&>(*quic_connection_persistent_info_)
        .quic_config_.SetConnectionOptionsToSend(connection_options);
  }
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_EQ(Network::Test::getLoopbackAddressString(version_),
            quic_connection_->peer_address().host().ToString());
  EXPECT_TRUE(!quic_session->received_ipv4_alternate_server_address().has_value() &&
              !quic_session->received_ipv6_alternate_server_address().has_value());
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());
  EXPECT_FALSE(quic_connection_->IsValidatingServerPreferredAddress());
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  std::string log = waitForAccessLog(access_log_name_, 0);
  EXPECT_THAT(log, testing::HasSubstr("200 \"foo\""));
}

// Validate that the correct transport parameter is sent when `send_disable_active_migration` is
// enabled.
TEST_P(QuicHttpIntegrationTest, SendDisableActiveMigration) {
  autonomous_upstream_ = true;
  config_helper_.addConfigModifier([=](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_static_resources()
        ->mutable_listeners(0)
        ->mutable_udp_listener_config()
        ->mutable_quic_options()
        ->mutable_send_disable_active_migration()
        ->set_value(true);
  });

  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_EQ(Network::Test::getLoopbackAddressString(version_),
            quic_connection_->peer_address().host().ToString());
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());

  // Validate the setting was transmitted.
  EXPECT_TRUE(
      quic::test::QuicConnectionPeer::ConnectionMigrationDisabled(quic_session->connection()));

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},
      {":path", "/test/long/url"},
      {":authority", "sni.lyft.com"},
      {":scheme", "http"},
      {AutonomousStream::RESPONSE_SIZE_BYTES, std::to_string(1024 * 1024)}};
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
}

TEST_P(QuicHttpIntegrationTest, RejectTraffic) {
  config_helper_.addConfigModifier([=](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    bootstrap.mutable_static_resources()
        ->mutable_listeners(0)
        ->mutable_udp_listener_config()
        ->mutable_quic_options()
        ->set_reject_new_connections(true);
  });

  initialize();
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  EXPECT_TRUE(codec_client_->disconnected());
  EXPECT_EQ(quic::QUIC_INVALID_VERSION,
            static_cast<EnvoyQuicClientSession*>(codec_client_->connection())->error());
}

// Validate that the transport parameter is not sent when `send_disable_active_migration` is
// unset.
TEST_P(QuicHttpIntegrationTest, UnsetSendDisableActiveMigration) {
  autonomous_upstream_ = true;

  // No config modifier to enable the setting.

  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_EQ(Network::Test::getLoopbackAddressString(version_),
            quic_connection_->peer_address().host().ToString());
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());

  // Validate the setting was not transmitted.
  EXPECT_FALSE(
      quic::test::QuicConnectionPeer::ConnectionMigrationDisabled(quic_session->connection()));

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},
      {":path", "/test/long/url"},
      {":authority", "sni.lyft.com"},
      {":scheme", "http"},
      {AutonomousStream::RESPONSE_SIZE_BYTES, std::to_string(1024 * 1024)}};
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
}

// Validate that debug visitors are attached to connections when configured.
TEST_P(QuicHttpIntegrationTest, ConnectionDebugVisitor) {
  autonomous_upstream_ = true;
  config_helper_.addConfigModifier([=](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto debug_visitor_config = bootstrap.mutable_static_resources()
                                    ->mutable_listeners(0)
                                    ->mutable_udp_listener_config()
                                    ->mutable_quic_options()
                                    ->mutable_connection_debug_visitor_config();
    debug_visitor_config->set_name("envoy.quic.connection_debug_visitor.basic");
    envoy::extensions::quic::connection_debug_visitor::v3::BasicConfig config;
    std::ignore = debug_visitor_config->mutable_typed_config()->PackFrom(config);
  });

  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  EXPECT_EQ(Network::Test::getLoopbackAddressString(version_),
            quic_connection_->peer_address().host().ToString());
  ASSERT_TRUE(quic_connection_->waitForHandshakeDone());

  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());

  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  std::string listener = version_ == Network::Address::IpVersion::v4 ? "127.0.0.1_0" : "[__1]_0";
  WAIT_FOR_LOG_CONTAINS(
      "info",
      fmt::format("Quic connection from {} with id {} closed {} with details:",
                  quic_connection_->self_address().ToString(),
                  quic_connection_->connection_id().ToString(),
                  quic::ConnectionCloseSourceToString(quic::ConnectionCloseSource::FROM_PEER)),
      {
        quic_session->close(Network::ConnectionCloseType::NoFlush);
        test_server_->waitForGauge(fmt::format("listener.{}.downstream_cx_active", listener),
                                   Eq(0u));
      });
}

TEST_P(QuicHttpIntegrationTest, StreamTimeoutWithHalfClose) {
  // Tighten the stream idle timeout to 400ms.
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        hcm.mutable_stream_idle_timeout()->set_seconds(0);
        hcm.mutable_stream_idle_timeout()->set_nanos(400 * 1000 * 1000);
      });
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  IntegrationStreamDecoderPtr response =
      codec_client_->makeRequestWithBody(default_request_headers_, "partial body", false);
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  quic::QuicStream* stream = quic_session->GetActiveStream(0);
  // Only send RESET_STREAM to close write side of this stream.
  quic_session->MaybeSendRstStreamFrame(
      stream->id(), quic::QuicResetStreamError::FromInternal(quic::QUIC_STREAM_NO_ERROR),
      stream->stream_bytes_written());

  // Wait for the server to timeout this request and the local reply.
  EXPECT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());

  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_rq_idle_timeout")->value());
  codec_client_->close();
}

TEST_P(QuicHttpIntegrationTest, QuicListenerFilterReceivesFirstPacketWithCmsg) {
  useAccessLog(fmt::format("%FILTER_STATE({}:PLAIN)%", TestFirstPacketReceivedFilterState::key()));
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
    envoy::config::core::v3::SocketCmsgHeaders* cmsg =
        listener->mutable_udp_listener_config()->mutable_quic_options()->add_save_cmsg_config();
    const bool is_ipv4 = GetParam() == Network::Address::IpVersion::v4;
    cmsg->mutable_level()->set_value(is_ipv4 ? IPPROTO_IP : IPPROTO_IPV6);
#ifdef __APPLE__
    cmsg->mutable_type()->set_value(is_ipv4 ? IP_RECVTOS : IPV6_PKTINFO);
#else
    cmsg->mutable_type()->set_value(is_ipv4 ? IP_TOS : IPV6_PKTINFO);
#endif
    cmsg->set_expected_size(128);
    auto* listener_filter = listener->add_listener_filters();
    listener_filter->set_name("envoy.filters.quic_listener.test");
    auto configuration = test::integration::filters::TestQuicListenerFilterConfig();
    configuration.set_added_value("foo");
    configuration.set_allow_server_migration(false);
    configuration.set_allow_client_migration(false);
    std::ignore = listener_filter->mutable_typed_config()->PackFrom(configuration);
  });
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  codec_client_->close();

  std::string log = waitForAccessLog(access_log_name_, 0);
  // Log format defined in TestFirstPacketReceivedFilterState::serializeAsString.
  std::vector<std::string> metrics = absl::StrSplit(log, ',');
  ASSERT_EQ(metrics.size(), 3);
  // onFirstPacketReceived was called only once.
  EXPECT_EQ(std::stoi(metrics.at(0)), 1);
  // first packet has length greater than zero.
  EXPECT_GT(std::stoi(metrics.at(1)), 0);
  // first packet has packet headers length greater than zero.
  EXPECT_GT(std::stoi(metrics.at(2)), 0);
}

TEST_P(QuicHttpIntegrationTest, SessionTicketResumptionWithStaticKeys) {
  concurrency_ = 1;
  config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_session_ticket_support",
                                    "true");
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ts = bootstrap.mutable_static_resources()
                   ->mutable_listeners(0)
                   ->mutable_filter_chains(0)
                   ->mutable_transport_socket();
    auto quic_transport_socket_config = MessageUtil::anyConvert<
        envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
        *ts->mutable_typed_config());
    auto* keys = quic_transport_socket_config.mutable_downstream_tls_context()
                     ->mutable_session_ticket_keys();
    // Session ticket keys must be exactly 80 bytes.
    keys->add_keys()->set_inline_bytes(std::string(80, '\x01'));
    std::ignore = ts->mutable_typed_config()->PackFrom(quic_transport_socket_config);
  });

  initialize();

  // First connection: full handshake.
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  EnvoyQuicClientSession* quic_session1 =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_FALSE(quic_session1->IsResumption());
  codec_client_->close();
  EXPECT_EQ(1, certificateSelections(test_server_->counters()));

  // Second connection: should resume via session ticket.
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EnvoyQuicClientSession* quic_session2 =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_TRUE(quic_session2->IsResumption());
  codec_client_->close();
  // A resumption also selects a certificate, although it presents none.
  EXPECT_EQ(2, certificateSelections(test_server_->counters()));
}

TEST_P(QuicHttpIntegrationTest, NoSessionTicketResumptionWithoutKeys) {
  concurrency_ = 1;
  config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_session_ticket_support",
                                    "true");
  // No session_ticket_keys configured — tickets should be disabled.
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  codec_client_->close();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EnvoyQuicClientSession* quic_session =
      static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  EXPECT_FALSE(quic_session->IsResumption());
  codec_client_->close();
}

class QuicKeylogIntegrationTest : public QuicHttpIntegrationTest {
public:
  // Allocates a temp key log file path, configures key_log on the listener
  // (if requested), and calls initialize().
  std::string setUpKeylog(bool configure, bool local_filter = false, bool remote_filter = false,
                          bool local_negative = false, bool remote_negative = false) {
    concurrency_ = 1;
    config_helper_.addRuntimeOverride("envoy.restart_features.quic_keylog_support", "true");
    const std::string path = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
    if (configure) {
      configureKeylog(path, local_filter, remote_filter, local_negative, remote_negative);
    }
    initialize();
    return path;
  }

  // Configures key_log on the listener's QuicDownstreamTransport via the
  // shared TCP TLS helper, so any future change to the key_log proto layout
  // flows through here automatically.
  void configureKeylog(const std::string& path, bool local_filter, bool remote_filter,
                       bool local_negative, bool remote_negative) {
    ConfigHelper::ServerSslOptions options;
    options.setTlsKeyLogFilter(local_filter, remote_filter, local_negative, remote_negative, path,
                               /*multiple_ips=*/false, version_);
    config_helper_.addConfigModifier([options](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ts = bootstrap.mutable_static_resources()
                     ->mutable_listeners(0)
                     ->mutable_filter_chains(0)
                     ->mutable_transport_socket();
      auto quic_transport = MessageUtil::anyConvert<
          envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
          *ts->mutable_typed_config());
      auto* common_tls =
          quic_transport.mutable_downstream_tls_context()->mutable_common_tls_context();
      ConfigHelper::initializeTlsKeyLog(*common_tls, options);
      std::ignore = ts->mutable_typed_config()->PackFrom(quic_transport);
    });
  }

  // Drive one QUIC handshake + request so the key log callback fires.
  void runOneRequest() {
    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    waitForNextUpstreamRequest(0);
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    codec_client_->close();
  }

  // QUIC always uses TLS 1.3, so all handshakes derive these five secrets.
  // Wait for all of them to be flushed to disk, then assert their presence.
  void assertKeylogPopulated(const std::string& path) {
    EXPECT_TRUE(api_->fileSystem().fileExists(path));
    constexpr uint32_t kExpectedSecrets = 5;
    std::vector<std::string> entries =
        waitForAccessLogEntries(path, /*client_connection=*/nullptr, kExpectedSecrets);
    const std::string log = absl::StrJoin(entries, "\n");
    EXPECT_THAT(log, testing::HasSubstr("CLIENT_HANDSHAKE_TRAFFIC_SECRET"));
    EXPECT_THAT(log, testing::HasSubstr("SERVER_HANDSHAKE_TRAFFIC_SECRET"));
    EXPECT_THAT(log, testing::HasSubstr("CLIENT_TRAFFIC_SECRET"));
    EXPECT_THAT(log, testing::HasSubstr("SERVER_TRAFFIC_SECRET"));
    EXPECT_THAT(log, testing::HasSubstr("EXPORTER_SECRET"));
  }

  void assertKeylogEmpty(const std::string& path) {
    EXPECT_TRUE(api_->fileSystem().fileExists(path));
    EXPECT_EQ(0, api_->fileSystem().fileSize(path));
  }
};

INSTANTIATE_TEST_SUITE_P(QuicHttpIntegrationTests, QuicKeylogIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(QuicKeylogIntegrationTest, KeylogNoFilter) {
  const std::string path = setUpKeylog(/*configure=*/true);
  runOneRequest();
  assertKeylogPopulated(path);
}

TEST_P(QuicKeylogIntegrationTest, KeylogLocalFilterMatches) {
  const std::string path = setUpKeylog(/*configure=*/true, /*local_filter=*/true);
  runOneRequest();
  assertKeylogPopulated(path);
}

TEST_P(QuicKeylogIntegrationTest, KeylogRemoteFilterMatches) {
  const std::string path = setUpKeylog(/*configure=*/true, /*local_filter=*/false,
                                       /*remote_filter=*/true);
  runOneRequest();
  assertKeylogPopulated(path);
}

TEST_P(QuicKeylogIntegrationTest, KeylogLocalAndRemoteFilterMatch) {
  const std::string path = setUpKeylog(/*configure=*/true, /*local_filter=*/true,
                                       /*remote_filter=*/true);
  runOneRequest();
  assertKeylogPopulated(path);
}

TEST_P(QuicKeylogIntegrationTest, KeylogLocalFilterNoMatch) {
  const std::string path = setUpKeylog(/*configure=*/true, /*local_filter=*/true,
                                       /*remote_filter=*/false, /*local_negative=*/true);
  runOneRequest();
  assertKeylogEmpty(path);
}

TEST_P(QuicKeylogIntegrationTest, KeylogRemoteFilterNoMatch) {
  const std::string path =
      setUpKeylog(/*configure=*/true, /*local_filter=*/false, /*remote_filter=*/true,
                  /*local_negative=*/false, /*remote_negative=*/true);
  runOneRequest();
  assertKeylogEmpty(path);
}

// The key log runtime flag installs the SSL_CTX callback, but maybeWriteKeyLog
// short-circuits when no key log file was opened.
TEST_P(QuicKeylogIntegrationTest, KeylogNotConfigured) {
  const std::string path = setUpKeylog(/*configure=*/false);
  runOneRequest();
  EXPECT_FALSE(api_->fileSystem().fileExists(path));
}

TEST_P(QuicHttpIntegrationTest, InconsistentContentLengthHeadersOnlyEnabled) {
  useAccessLog("%RESPONSE_CODE% %RESPONSE_CODE_DETAILS% %RESPONSE_FLAGS%");
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;

  // Adjust stream idle timeout to 1 second to timeout faster during request hanging.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) { hcm.mutable_stream_idle_timeout()->set_seconds(1); });

  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.quic_validate_headers_only_content_length", "true");

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},
      {":path", "/test/long/url"},
      {":authority", "sni.lyft.com"},
      {":scheme", "http"},
      {"content-length", "10"} // Inconsistent content-length
  };

  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);

  // We expect the request to be reset downstream.
  ASSERT_TRUE(response->waitForReset());
  EXPECT_FALSE(response->complete());

  // Verify access log contains 0 response code, http3.inconsistent_content_length, and DPE flag
  std::string log = waitForAccessLog(access_log_name_, 0);
  EXPECT_THAT(log, testing::HasSubstr("0 http3.inconsistent_content_length DPE"));
}

TEST_P(QuicHttpIntegrationTest, InconsistentContentLengthHeadersOnlyDisabled) {
  useAccessLog("%RESPONSE_CODE% %RESPONSE_CODE_DETAILS% %RESPONSE_FLAGS%");
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;

  // Adjust stream idle timeout to 1 second to timeout faster during request hanging.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) { hcm.mutable_stream_idle_timeout()->set_seconds(1); });

  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.quic_validate_headers_only_content_length", "false");

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"},
      {":path", "/test/long/url"},
      {":authority", "sni.lyft.com"},
      {":scheme", "http"},
      {"content-length", "10"} // Inconsistent content-length
  };

  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);

  // Since the flag is disabled, Envoy forwards the request to the H1 backend.
  // The autonomous upstream will receive it, but will hang waiting for the body.
  // Envoy's stream idle timeout should trigger after 1s and return 504 Gateway Timeout.
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("504", response->headers().getStatusValue());

  // Verify access log contains 504 response code, stream_idle_timeout, and SI flag (entry index 0)
  std::string log = waitForAccessLog(access_log_name_, 0);
  EXPECT_THAT(log, testing::HasSubstr("504 stream_idle_timeout SI"));

  codec_client_->close();
}

TEST_P(QuicHttpIntegrationTest, FirstRequestSucceedsWithoutEnvoyBugOnNewConnection) {
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));

  // first request on the new connection.
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_TRUE(response1->complete());
  EXPECT_EQ("200", response1->headers().getStatusValue());

  // second request on the same connection.
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_TRUE(response2->complete());
  EXPECT_EQ("200", response2->headers().getStatusValue());

  test_server_->waitForCounter("server.envoy_bug_failures", testing::Eq(0));

  codec_client_->close();
}

class QuicUpstreamAutoHostSniIntegrationTest : public QuicHttpIntegrationTest {
public:
  void initialize() override {
    setUpstreamProtocol(Http::CodecType::HTTP3);
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      cluster->mutable_load_assignment()
          ->mutable_endpoints(0)
          ->mutable_lb_endpoints(0)
          ->mutable_endpoint()
          ->set_hostname(upstream_hostname_);
      // Turn off `auto_sni` so that the request host does not override the SNI.
      auto& protocol_options = (*cluster->mutable_typed_extension_protocol_options())
          ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"];
      auto http_protocol_options =
          MessageUtil::anyConvert<ConfigHelper::HttpProtocolOptions>(protocol_options);
      http_protocol_options.mutable_upstream_http_protocol_options()->set_auto_sni(false);
      std::ignore = protocol_options.PackFrom(http_protocol_options);
      auto* transport_socket = cluster->mutable_transport_socket();
      auto quic_transport = MessageUtil::anyConvert<
          envoy::extensions::transport_sockets::quic::v3::QuicUpstreamTransport>(
          transport_socket->typed_config());
      quic_transport.mutable_upstream_tls_context()->set_auto_host_sni(true);
      std::ignore = transport_socket->mutable_typed_config()->PackFrom(quic_transport);
    });
    QuicHttpIntegrationTest::initialize();
  }

  // Sends a request through the HTTP/3 cluster and checks the SNI that the upstream received.
  void expectUpstreamSni(absl::string_view expected_sni) {
    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    waitForNextUpstreamRequest();
    std::string sni;
    ASSERT_TRUE(fake_upstream_connection_->sharedConnection().executeOnDispatcher(
        [&sni](Network::Connection& connection) { sni = connection.ssl()->sni(); }));
    EXPECT_EQ(expected_sni, sni);
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
    codec_client_->close();
  }

  std::string upstream_hostname_{"upstream.lyft.com"};
};

INSTANTIATE_TEST_SUITE_P(QuicHttpIntegrationTests, QuicUpstreamAutoHostSniIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// The upstream host's hostname takes precedence over the configured SNI.
TEST_P(QuicUpstreamAutoHostSniIntegrationTest, UsesHostname) {
  initialize();
  expectUpstreamSni("upstream.lyft.com");
}

// The server certificate is validated against the upstream host's hostname.
TEST_P(QuicUpstreamAutoHostSniIntegrationTest, FailsWhenCertificateDoesNotMatchHostname) {
  upstream_hostname_ = "upstream.example.com";
  initialize();
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  test_server_->waitForCounter(
      "http3.upstream.tx.quic_connection_close_error_code_QUIC_TLS_CERTIFICATE_UNKNOWN", Eq(1));
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_connect_fail", Eq(1));
  codec_client_->close();
}

// Hostnames that are not valid SNI fall back to the configured SNI.
TEST_P(QuicUpstreamAutoHostSniIntegrationTest, UsesConfiguredSniWithIpHostname) {
  upstream_hostname_ = Network::Test::getLoopbackAddressString(version_);
  initialize();
  expectUpstreamSni("foo.lyft.com");
}

// Disabling the runtime guard restores the previous behavior.
TEST_P(QuicUpstreamAutoHostSniIntegrationTest, UsesConfiguredSniWithRuntimeGuardDisabled) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_upstream_auto_host_sni",
                                    "false");
  upstream_hostname_ = "upstream.example.com";
  initialize();
  expectUpstreamSni("foo.lyft.com");
}

} // namespace Quic
} // namespace Envoy
