#include <functional>

#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/transport_sockets/quic/v3/quic_transport.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls_spiffe_validator_config.pb.h"

#include "source/common/config/utility.h"
#include "source/common/quic/quic_ssl_connection_info.h"
#include "source/common/tls/cert_validator/san_matcher.h"

#include "test/common/config/dummy_config.pb.h"
#include "test/common/tls/cert_validator/timed_cert_validator.h"
#include "test/integration/quic_http_integration_test.h"
#include "test/integration/ssl_utility.h"
#include "test/test_common/logging.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Quic {

class QuicMtlsIntegrationTest : public QuicHttpIntegrationTestBase,
                                public testing::TestWithParam<Network::Address::IpVersion> {
public:
  QuicMtlsIntegrationTest()
      : QuicHttpIntegrationTestBase(GetParam(),
                                    ConfigHelper::httpProxyConfig(/*downstream_use_quic=*/true)) {}

  // Configures the downstream QUIC listener for mTLS using the integration certs.
  void setupServerWithClientCertValidation(const std::string& client_ca_cert = "cacert.pem",
                                           const std::string& server_cert = "servercert.pem",
                                           const std::string& server_key = "serverkey.pem",
                                           bool require_client_cert = true,
                                           bool accept_untrusted = false,
                                           bool enable_resumption = false) {
    config_helper_.addConfigModifier([=](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* transport_socket = bootstrap.mutable_static_resources()
                                   ->mutable_listeners(0)
                                   ->mutable_filter_chains(0)
                                   ->mutable_transport_socket();

      envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport quic_config;
      auto unpack_result =
          MessageUtil::unpackTo(*transport_socket->mutable_typed_config(), quic_config);
      ASSERT_TRUE(unpack_result.ok());

      // Early data requires resumption, so keep the two consistent.
      quic_config.mutable_enable_early_data()->set_value(enable_resumption);
      quic_config.mutable_enable_resumption()->set_value(enable_resumption);

      auto* tls_context = quic_config.mutable_downstream_tls_context();
      tls_context->mutable_require_client_certificate()->set_value(require_client_cert);

      auto* server_cert_config = tls_context->mutable_common_tls_context()->add_tls_certificates();
      server_cert_config->mutable_certificate_chain()->set_filename(
          TestEnvironment::runfilesPath("test/config/integration/certs/" + server_cert));
      server_cert_config->mutable_private_key()->set_filename(
          TestEnvironment::runfilesPath("test/config/integration/certs/" + server_key));

      // Add a validation context whenever a CA is provided, independent of `require_client_cert`,
      // so a listener without the requirement exercises optional mTLS.
      if (!client_ca_cert.empty()) {
        auto* validation_context =
            tls_context->mutable_common_tls_context()->mutable_validation_context();
        validation_context->mutable_trusted_ca()->set_filename(
            TestEnvironment::runfilesPath("test/config/integration/certs/" + client_ca_cert));
        if (accept_untrusted) {
          validation_context->set_trust_chain_verification(
              envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext::
                  ACCEPT_UNTRUSTED);
        }
      }

      ASSERT_TRUE(transport_socket->mutable_typed_config()->PackFrom(quic_config));
    });

    setupXfccHeaderConfig();
  }

  // Forwards the client certificate details on the upstream request via XFCC.
  void setupXfccHeaderConfig() {
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          hcm.set_forward_client_cert_details(
              envoy::extensions::filters::network::http_connection_manager::v3::
                  HttpConnectionManager::SANITIZE_SET);

          auto* cert_details = hcm.mutable_set_current_client_cert_details();
          cert_details->mutable_subject()->set_value(true);
          cert_details->set_cert(true);
          cert_details->set_chain(true);
          cert_details->set_uri(true);
          cert_details->set_dns(true);
        });
  }

  void verifyServerSideClientCertInfo(const std::string& expected_subject_contains = "") {
    auto xfcc_headers =
        upstream_request_->headers().get(Http::LowerCaseString("x-forwarded-client-cert"));
    ASSERT_FALSE(xfcc_headers.empty());

    const std::string xfcc_value = std::string(xfcc_headers[0]->value().getStringView());
    EXPECT_FALSE(xfcc_value.empty());

    if (!expected_subject_contains.empty()) {
      EXPECT_THAT(xfcc_value, testing::HasSubstr("Subject="));
      EXPECT_THAT(xfcc_value, testing::HasSubstr(expected_subject_contains));
    }
  }

  void verifyClientSideServerCertInfo() {
    auto* quic_session = static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
    ASSERT_NE(quic_session, nullptr);
    ASSERT_NE(quic_session->ssl(), nullptr);

    auto ssl_info = quic_session->ssl();
    EXPECT_TRUE(ssl_info->peerCertificatePresented());
    EXPECT_TRUE(ssl_info->peerCertificateValidated());
    EXPECT_FALSE(ssl_info->sha256PeerCertificateDigest().empty());
    EXPECT_FALSE(ssl_info->subjectPeerCertificate().empty());
    EXPECT_FALSE(ssl_info->serialNumberPeerCertificate().empty());
  }

  void expectConnectionFailure(absl::string_view expected_error_contains) {
    // Use `wait_till_connected = false` because QUIC may briefly report the
    // connection as established once the client has 1-RTT keys, before the
    // server's CONNECTION_CLOSE arrives.
    codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt,
                                          std::nullopt, /*wait_till_connected=*/false);
    ASSERT_TRUE(codec_client_->waitForDisconnect());
    ASSERT_NE(codec_client_->connection(), nullptr);
    const std::string failure_reason(codec_client_->connection()->transportFailureReason());
    EXPECT_FALSE(failure_reason.empty());
    EXPECT_THAT(failure_reason, testing::HasSubstr(expected_error_contains));
  }

  // Opens a new connection and sends a request, asserting a 200 response.
  void sendRequestAndExpectSuccess() {
    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  void expectResumption(bool expected) {
    EXPECT_EQ(expected,
              static_cast<EnvoyQuicClientSession*>(codec_client_->connection())->IsResumption());
  }

  // Completes a full mTLS handshake, then verifies that a second connection resumes the cached
  // session while the configuration is unchanged.
  void establishAndResumeMtlsSession() {
    sendRequestAndExpectSuccess();
    expectResumption(false);
    codec_client_->close();

    sendRequestAndExpectSuccess();
    expectResumption(true);
    codec_client_->close();
  }

  // Applies `mutate` to the downstream client certificate validation context in `bootstrap`.
  static void mutateDownstreamValidationContext(
      envoy::config::bootstrap::v3::Bootstrap& bootstrap,
      const std::function<void(
          envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext&)>& mutate) {
    auto* transport_socket = bootstrap.mutable_static_resources()
                                 ->mutable_listeners(0)
                                 ->mutable_filter_chains(0)
                                 ->mutable_transport_socket();
    envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport quic_config;
    ASSERT_TRUE(MessageUtil::unpackTo(*transport_socket->mutable_typed_config(), quic_config).ok());
    mutate(*quic_config.mutable_downstream_tls_context()
                ->mutable_common_tls_context()
                ->mutable_validation_context());
    ASSERT_TRUE(transport_socket->mutable_typed_config()->PackFrom(quic_config));
  }

  // Uses the timed test validator for the downstream client certificate validation, with
  // `validator_config` as its config.
  static void
  setTimedCertValidator(envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext&
                            validation_context,
                        absl::string_view validator_config) {
    auto* custom_validator_config = validation_context.mutable_custom_validator_config();
    custom_validator_config->set_name("envoy.tls.cert_validator.timed_cert_validator");
    test::common::config::DummyConfig dummy_config;
    dummy_config.set_a(std::string(validator_config));
    ASSERT_TRUE(custom_validator_config->mutable_typed_config()->PackFrom(dummy_config));
  }

  // Applies an in-place LDS update that mutates the downstream client certificate validation
  // context, then waits for the previous filter chain to drain.
  void updateDownstreamValidationContext(
      std::function<
          void(envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext&)>
          mutate) {
    ConfigHelper new_config_helper(version_, config_helper_.bootstrap());
    new_config_helper.addConfigModifier(
        [mutate](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          mutateDownstreamValidationContext(bootstrap, mutate);
        });
    ++lds_version_;
    new_config_helper.setLds(absl::StrCat(lds_version_));
    test_server_->waitForCounter("listener_manager.listener_in_place_updated",
                                 testing::Ge(lds_version_));
    test_server_->waitForGauge("listener_manager.total_filter_chains_draining", testing::Ge(1));
    test_server_->waitForGauge("listener_manager.total_filter_chains_draining", testing::Eq(0));
  }

  // The number of LDS updates applied by updateDownstreamValidationContext().
  uint64_t lds_version_{0};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, QuicMtlsIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Successful mTLS connection where the client presents a valid certificate, the
// server validates it, and the client cert details are forwarded via XFCC.
TEST_P(QuicMtlsIntegrationTest, SuccessfulMtlsWithClientCertificate) {
  setupServerWithClientCertValidation();
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();
  verifyServerSideClientCertInfo("Test Frontend Team");

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  verifyClientSideServerCertInfo();
  codec_client_->close();
}

// Comprehensive coverage of the client-side `Ssl::ConnectionInfo` peer
// certificate fields exposed via QUIC.
TEST_P(QuicMtlsIntegrationTest, ComprehensiveCertificateInfoExtraction) {
  setupServerWithClientCertValidation();
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  auto* quic_session = static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  auto ssl_info = quic_session->ssl();

  EXPECT_TRUE(ssl_info->peerCertificatePresented());
  EXPECT_TRUE(ssl_info->peerCertificateValidated());

  EXPECT_EQ(ssl_info->sha256PeerCertificateDigest().length(), 64);
  EXPECT_EQ(ssl_info->sha1PeerCertificateDigest().length(), 40);

  EXPECT_FALSE(ssl_info->sha256PeerCertificateChainDigests().empty());
  EXPECT_FALSE(ssl_info->sha1PeerCertificateChainDigests().empty());

  EXPECT_FALSE(ssl_info->uriSanPeerCertificate().empty());
  EXPECT_FALSE(ssl_info->dnsSansPeerCertificate().empty());

  EXPECT_TRUE(ssl_info->validFromPeerCertificate().has_value());
  EXPECT_TRUE(ssl_info->expirationPeerCertificate().has_value());

  EXPECT_FALSE(ssl_info->tlsVersion().empty());
  EXPECT_NE(ssl_info->ciphersuiteId(), 0xffff);
  EXPECT_FALSE(ssl_info->ciphersuiteString().empty());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  codec_client_->close();
}

// The handshake fails when a client connects without a certificate to a
// listener that requires one.
TEST_P(QuicMtlsIntegrationTest, ClientWithoutCertRejectedWhenRequired) {
  setupServerWithClientCertValidation();
  ssl_client_option_.no_cert_ = true;
  initialize();
  expectConnectionFailure("certificate required");
}

// A client certificate that does not chain to the configured trust anchor is rejected.
TEST_P(QuicMtlsIntegrationTest, ClientCertUntrustedCaRejected) {
  setupServerWithClientCertValidation("upstreamcacert.pem");
  initialize();
  expectConnectionFailure("");
}

// A listener without `require_client_certificate` accepts a client without a
// certificate and emits no XFCC header.
TEST_P(QuicMtlsIntegrationTest, ServerWithoutClientCertRequirement) {
  setupServerWithClientCertValidation("", "servercert.pem", "serverkey.pem", false);
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  auto xfcc_headers =
      upstream_request_->headers().get(Http::LowerCaseString("x-forwarded-client-cert"));
  EXPECT_TRUE(xfcc_headers.empty());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  verifyClientSideServerCertInfo();
  codec_client_->close();
}

// Optional mTLS validates and forwards a client certificate that the client presents, and the
// server marks the peer certificate validated.
TEST_P(QuicMtlsIntegrationTest, OptionalClientCertPresentedIsValidated) {
  useAccessLog("%CEL(connection.mtls)% %CEL(connection.peer_certificate_valid)%");
  setupServerWithClientCertValidation("cacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/false);
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();
  verifyServerSideClientCertInfo("Test Frontend Team");

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_THAT(waitForAccessLog(access_log_name_), testing::HasSubstr("true true"));

  codec_client_->close();
}

// Optional mTLS accepts a client that presents no certificate. No XFCC header is emitted and the
// server does not mark the peer certificate validated.
TEST_P(QuicMtlsIntegrationTest, OptionalClientCertAbsentAccepted) {
  useAccessLog("%CEL(connection.mtls)% %CEL(connection.peer_certificate_valid)%");
  setupServerWithClientCertValidation("cacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/false);
  ssl_client_option_.no_cert_ = true;
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  auto xfcc_headers =
      upstream_request_->headers().get(Http::LowerCaseString("x-forwarded-client-cert"));
  EXPECT_TRUE(xfcc_headers.empty());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_THAT(waitForAccessLog(access_log_name_), testing::HasSubstr("false false"));

  codec_client_->close();
}

// Optional mTLS rejects a client that presents a certificate that does not chain to the trust
// anchor. Only the absence of a certificate is tolerated.
TEST_P(QuicMtlsIntegrationTest, OptionalClientCertUntrustedRejected) {
  setupServerWithClientCertValidation("upstreamcacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/false);
  initialize();
  expectConnectionFailure("");
}

// A required client certificate that does not chain to the trust anchor is accepted when
// `trust_chain_verification` is `ACCEPT_UNTRUSTED`. The access log shows the certificate was
// presented but not marked valid.
TEST_P(QuicMtlsIntegrationTest, RequiredClientCertAcceptUntrusted) {
  useAccessLog("%CEL(connection.mtls)% %CEL(connection.peer_certificate_valid)%");
  setupServerWithClientCertValidation("upstreamcacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/true, /*accept_untrusted=*/true);
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_THAT(waitForAccessLog(access_log_name_), testing::HasSubstr("true false"));

  codec_client_->close();
}

// XFCC carries the client certificate subject and the URL-encoded leaf cert.
TEST_P(QuicMtlsIntegrationTest, XfccHeaderComprehensiveValidation) {
  setupServerWithClientCertValidation();
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  auto xfcc_headers =
      upstream_request_->headers().get(Http::LowerCaseString("x-forwarded-client-cert"));
  ASSERT_FALSE(xfcc_headers.empty());

  const std::string xfcc_value = std::string(xfcc_headers[0]->value().getStringView());
  EXPECT_THAT(xfcc_value, testing::HasSubstr("Subject="));
  EXPECT_THAT(xfcc_value, testing::HasSubstr("Cert="));

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  codec_client_->close();
}

// Validation with an intermediate CA certificate in the trust chain.
TEST_P(QuicMtlsIntegrationTest, IntermediateCaCertificateChainValidation) {
  setupServerWithClientCertValidation("intermediate_ca_cert_chain.pem");
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();
  verifyServerSideClientCertInfo("CN=Test");

  auto xfcc_headers =
      upstream_request_->headers().get(Http::LowerCaseString("x-forwarded-client-cert"));
  const std::string xfcc_value = std::string(xfcc_headers[0]->value().getStringView());
  EXPECT_THAT(xfcc_value, testing::HasSubstr("Chain="));

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  codec_client_->close();
}

// XFCC is emitted for each request multiplexed on the same mTLS connection.
TEST_P(QuicMtlsIntegrationTest, MultipleRequestsOnSameMtlsConnection) {
  setupServerWithClientCertValidation();
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));

  for (int i = 0; i < 3; ++i) {
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    waitForNextUpstreamRequest();
    verifyServerSideClientCertInfo("Test Frontend Team");
    upstream_request_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  codec_client_->close();
}

// SAN matching against the client certificate succeeds when the URI SAN
// matches the configured matcher.
TEST_P(QuicMtlsIntegrationTest, SubjectAlternativeNameValidation) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* transport_socket = bootstrap.mutable_static_resources()
                                 ->mutable_listeners(0)
                                 ->mutable_filter_chains(0)
                                 ->mutable_transport_socket();

    envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport quic_config;
    auto unpack_result =
        MessageUtil::unpackTo(*transport_socket->mutable_typed_config(), quic_config);
    ASSERT_TRUE(unpack_result.ok());

    auto* tls_context = quic_config.mutable_downstream_tls_context();
    tls_context->mutable_require_client_certificate()->set_value(true);

    auto* server_cert = tls_context->mutable_common_tls_context()->add_tls_certificates();
    server_cert->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/servercert.pem"));
    server_cert->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/serverkey.pem"));

    auto* validation_context =
        tls_context->mutable_common_tls_context()->mutable_validation_context();
    validation_context->mutable_trusted_ca()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/cacert.pem"));

    auto* san_matcher = validation_context->add_match_typed_subject_alt_names();
    san_matcher->set_san_type(
        envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::URI);
    san_matcher->mutable_matcher()->set_exact("spiffe://lyft.com/frontend-team");

    ASSERT_TRUE(transport_socket->mutable_typed_config()->PackFrom(quic_config));
  });

  setupXfccHeaderConfig();
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();
  verifyServerSideClientCertInfo("Test Frontend Team");

  auto xfcc_headers =
      upstream_request_->headers().get(Http::LowerCaseString("x-forwarded-client-cert"));
  const std::string xfcc_value = std::string(xfcc_headers[0]->value().getStringView());
  EXPECT_THAT(xfcc_value, testing::HasSubstr("URI=spiffe://lyft.com/frontend-team"));

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  codec_client_->close();
}

// TLS version, cipher suite, and ALPN are populated on a QUIC mTLS connection.
TEST_P(QuicMtlsIntegrationTest, TlsVersionAndCipherSuiteInformation) {
  setupServerWithClientCertValidation();
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  auto* quic_session = static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  auto ssl_info = quic_session->ssl();

  EXPECT_FALSE(ssl_info->tlsVersion().empty());
  EXPECT_NE(ssl_info->ciphersuiteId(), 0xffff);
  EXPECT_FALSE(ssl_info->ciphersuiteString().empty());
  EXPECT_FALSE(ssl_info->alpn().empty());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  codec_client_->close();
}

// Coverage for the remaining `QuicSslConnectionInfo` accessors that are not
// already exercised by the XFCC pipeline.
TEST_P(QuicMtlsIntegrationTest, QuicSslConnectionInfoComprehensiveCoverage) {
  setupServerWithClientCertValidation();
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  auto* quic_session = static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  auto ssl_info = quic_session->ssl();

  EXPECT_FALSE(ssl_info->issuerPeerCertificate().empty());
  EXPECT_TRUE(ssl_info->parsedSubjectPeerCertificate().has_value());

  auto serial_numbers = ssl_info->serialNumbersPeerCertificates();
  EXPECT_FALSE(serial_numbers.empty());
  for (const auto& serial : serial_numbers) {
    EXPECT_FALSE(serial.empty());
  }

  // IP, email, otherName SANs and OIDs may or may not be populated for the integration test
  // certificate, so assert repeated reads are stable rather than asserting specific values.
  auto to_vector = [](absl::Span<const std::string> span) {
    return std::vector<std::string>(span.begin(), span.end());
  };
  EXPECT_EQ(to_vector(ssl_info->ipSansPeerCertificate()),
            to_vector(ssl_info->ipSansPeerCertificate()));
  EXPECT_EQ(to_vector(ssl_info->emailSansPeerCertificate()),
            to_vector(ssl_info->emailSansPeerCertificate()));
  EXPECT_EQ(to_vector(ssl_info->othernameSansPeerCertificate()),
            to_vector(ssl_info->othernameSansPeerCertificate()));
  EXPECT_EQ(to_vector(ssl_info->oidsPeerCertificate()), to_vector(ssl_info->oidsPeerCertificate()));

  // Local certificate accessors return empty for QUIC.
  EXPECT_TRUE(ssl_info->ipSansLocalCertificate().empty());
  EXPECT_TRUE(ssl_info->emailSansLocalCertificate().empty());
  EXPECT_TRUE(ssl_info->othernameSansLocalCertificate().empty());
  EXPECT_TRUE(ssl_info->oidsLocalCertificate().empty());

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  codec_client_->close();
}

// `peerCertificateSanMatches` returns true when a SAN of the leaf matches the supplied matcher
// and false otherwise.
TEST_P(QuicMtlsIntegrationTest, PeerCertificateSanMatcherCoverage) {
  setupServerWithClientCertValidation();
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  auto* quic_session = static_cast<EnvoyQuicClientSession*>(codec_client_->connection());
  auto ssl_info = quic_session->ssl();

  const auto dns_sans = ssl_info->dnsSansPeerCertificate();
  ASSERT_FALSE(dns_sans.empty());
  Extensions::TransportSockets::Tls::DnsExactStringSanMatcher matching_matcher(dns_sans[0]);
  EXPECT_TRUE(ssl_info->peerCertificateSanMatches(matching_matcher));

  Extensions::TransportSockets::Tls::DnsExactStringSanMatcher non_matching_matcher(
      "nonexistent.example.com");
  EXPECT_FALSE(ssl_info->peerCertificateSanMatches(non_matching_matcher));

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  codec_client_->close();
}

// A session established under one certificate validation configuration cannot be resumed under a
// different one. Resumption succeeds while the configuration is unchanged, but once the trust
// anchor changes the cached session is refused and a full handshake re-validates the client
// certificate. Without this scoping a resumed connection would silently reuse the previous
// validation verdict.
TEST_P(QuicMtlsIntegrationTest, MtlsResumptionScopedToValidationConfig) {
  concurrency_ = 1;
  setupServerWithClientCertValidation("cacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/true, /*accept_untrusted=*/false,
                                      /*enable_resumption=*/true);
  initialize();

  establishAndResumeMtlsSession();

  // Change the trust anchor to one that does not sign the client certificate.
  updateDownstreamValidationContext(
      [](envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& ctx) {
        ctx.mutable_trusted_ca()->set_filename(
            TestEnvironment::runfilesPath("test/config/integration/certs/upstreamcacert.pem"));
      });

  // The cached session was scoped to the previous trust anchor, so resumption is refused, and the
  // full handshake re-validates the client certificate against the new trust anchor and rejects it.
  EXPECT_LOG_CONTAINS("debug", "QUIC client certificate validation rejected",
                      { expectConnectionFailure(""); });
}

// A configuration change that keeps the client certificate valid still refuses a cached session,
// but the full handshake succeeds because the certificate validates against the unchanged trust
// anchor.
TEST_P(QuicMtlsIntegrationTest, MtlsResumptionRefusedButRequestSucceedsWhenCertRemainsValid) {
  concurrency_ = 1;
  setupServerWithClientCertValidation("cacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/true, /*accept_untrusted=*/false,
                                      /*enable_resumption=*/true);
  initialize();

  establishAndResumeMtlsSession();

  // Allow expired certificates. This keeps the client certificate valid but changes the session id
  // context, so the cached session no longer matches.
  updateDownstreamValidationContext(
      [](envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& ctx) {
        ctx.set_allow_expired_certificate(true);
      });

  // Resumption is refused because the session id context changed, but the full handshake validates
  // the client certificate against the unchanged trust anchor, so the request succeeds.
  sendRequestAndExpectSuccess();
  expectResumption(false);
  codec_client_->close();
}

// A certificate validator that doesn't support session resumption makes the listener refuse a
// session that it issued while its validator supported resumption. The config of the timed test
// validator, which decides whether it supports resumption, isn't part of the session context id, so
// the session resumes after an update to another config that supports resumption.
TEST_P(QuicMtlsIntegrationTest, ResumptionRefusedWhenCertValidatorOptsOut) {
  concurrency_ = 1;
  setupServerWithClientCertValidation("cacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/false, /*accept_untrusted=*/false,
                                      /*enable_resumption=*/true);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    mutateDownstreamValidationContext(
        bootstrap,
        [](envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& ctx) {
          setTimedCertValidator(ctx, "first");
        });
  });
  ssl_client_option_.no_cert_ = true;
  initialize();

  establishAndResumeMtlsSession();

  // The validator still supports resumption, so the cached session resumes.
  updateDownstreamValidationContext(
      [](envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& ctx) {
        setTimedCertValidator(ctx, "second");
      });
  sendRequestAndExpectSuccess();
  expectResumption(true);
  codec_client_->close();

  // The validator no longer supports resumption, so the cached session is refused.
  updateDownstreamValidationContext(
      [](envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext& ctx) {
        setTimedCertValidator(
            ctx, Extensions::TransportSockets::Tls::TimedCertValidatorFactory::NoSessionResumption);
      });
  sendRequestAndExpectSuccess();
  expectResumption(false);
  codec_client_->close();
}

// The listener's TLS handshake stats count the client certificate of QUIC mTLS connections. The
// resumed connection receives no certificate, but reports the one of the session it resumes, like
// a TCP TLS connection does.
TEST_P(QuicMtlsIntegrationTest, TlsHandshakeStatsWithClientCertificate) {
  concurrency_ = 1;
  setupServerWithClientCertValidation("cacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/true, /*accept_untrusted=*/false,
                                      /*enable_resumption=*/true);
  initialize();

  establishAndResumeMtlsSession();

  test_server_->waitForCounter(listenerStatPrefix("ssl.handshake"), testing::Eq(2u));
  EXPECT_EQ(1u, test_server_->counter(listenerStatPrefix("ssl.session_reused"))->value());
  EXPECT_EQ(0u, test_server_->counter(listenerStatPrefix("ssl.no_certificate"))->value());
  // The client certificate is RSA, so the client signs the handshake with `rsa_pss_rsae_sha256`.
  // As with the certificate, the resumed connection reports the signature of the session it
  // resumes.
  Stats::CounterSharedPtr sigalgs =
      test_server_->counter(listenerStatPrefix("ssl.sigalgs.rsa_pss_rsae_sha256"));
  ASSERT_NE(nullptr, sigalgs);
  EXPECT_EQ(2u, sigalgs->value());
}

// A client that is asked for an optional certificate and sends none counts in the listener's
// `no_certificate` stat.
TEST_P(QuicMtlsIntegrationTest, TlsHandshakeStatsOptionalClientCertAbsent) {
  setupServerWithClientCertValidation("cacert.pem", "servercert.pem", "serverkey.pem",
                                      /*require_client_cert=*/false);
  ssl_client_option_.no_cert_ = true;
  initialize();

  sendRequestAndExpectSuccess();
  codec_client_->close();

  test_server_->waitForCounter(listenerStatPrefix("ssl.handshake"), testing::Eq(1u));
  EXPECT_EQ(1u, test_server_->counter(listenerStatPrefix("ssl.no_certificate"))->value());
  EXPECT_EQ(nullptr, test_server_->counter(listenerStatPrefix("ssl.sigalgs.rsa_pss_rsae_sha256")));
}

// Upstream HTTP/3 connections to a server presenting a certificate with only a URI SAN, as an
// X.509 SVID does. The fake upstream serves the URI-only test certificate instead of the default
// one.
class QuicUpstreamUriSanIntegrationTest : public QuicMtlsIntegrationTest {
public:
  Network::DownstreamTransportSocketFactoryPtr
  createUpstreamTlsContext(const FakeUpstreamConfig& upstream_config) override {
    RELEASE_ASSERT(upstream_config.upstream_protocol_ == Http::CodecType::HTTP3, "");
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    auto* certs = tls_context.mutable_common_tls_context()->add_tls_certificates();
    certs->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/common/tls/test_data/san_uri_cert.pem"));
    certs->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/common/tls/test_data/san_uri_key.pem"));
    envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport quic_config;
    quic_config.mutable_downstream_tls_context()->MergeFrom(tls_context);
    return createQuicUpstreamTlsContext(quic_config);
  }

  // Points the cluster's QUIC upstream TLS context at the CA of the URI-only certificate, with an
  // SNI that is not a DNS name, and optionally a URI SAN matcher for the certificate's identity,
  // the SPIFFE validator or auto_sni_san_validation.
  void setupUpstreamValidation(bool with_san_matcher, bool with_spiffe_validator = false,
                               bool with_auto_sni_san_validation = false) {
    setUpstreamProtocol(Http::CodecType::HTTP3);
    config_helper_.addConfigModifier(
        [with_san_matcher, with_spiffe_validator,
         with_auto_sni_san_validation](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* transport_socket =
              bootstrap.mutable_static_resources()->mutable_clusters(0)->mutable_transport_socket();
          envoy::extensions::transport_sockets::quic::v3::QuicUpstreamTransport quic_config;
          ASSERT_TRUE(
              MessageUtil::unpackTo(*transport_socket->mutable_typed_config(), quic_config).ok());
          auto* tls_context = quic_config.mutable_upstream_tls_context();
          tls_context->set_sni("not-a-dns-name");
          tls_context->set_auto_sni_san_validation(with_auto_sni_san_validation);
          auto* validation_context =
              tls_context->mutable_common_tls_context()->mutable_validation_context();
          if (with_spiffe_validator) {
            envoy::extensions::transport_sockets::tls::v3::SPIFFECertValidatorConfig spiffe_config;
            auto* trust_domain = spiffe_config.add_trust_domains();
            trust_domain->set_name("lyft.com");
            trust_domain->mutable_trust_bundle()->set_filename(
                TestEnvironment::runfilesPath("test/common/tls/test_data/ca_cert.pem"));
            auto* custom_validator = validation_context->mutable_custom_validator_config();
            custom_validator->set_name("envoy.tls.cert_validator.spiffe");
            ASSERT_TRUE(custom_validator->mutable_typed_config()->PackFrom(spiffe_config));
          } else {
            validation_context->mutable_trusted_ca()->set_filename(
                TestEnvironment::runfilesPath("test/common/tls/test_data/ca_cert.pem"));
          }
          if (with_san_matcher) {
            auto* san_matcher = validation_context->add_match_typed_subject_alt_names();
            san_matcher->set_san_type(
                envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::URI);
            san_matcher->mutable_matcher()->set_exact("spiffe://lyft.com/test-team");
          }
          ASSERT_TRUE(transport_socket->mutable_typed_config()->PackFrom(quic_config));
        });
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, QuicUpstreamUriSanIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// With a URI SAN matcher the upstream handshake succeeds although the server certificate has no
// DNS SAN matching the SNI.
TEST_P(QuicUpstreamUriSanIntegrationTest, UriSanMatcherWithoutDnsSan) {
  setupUpstreamValidation(/*with_san_matcher=*/true);
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->close();
}

// The SPIFFE validator owns the identity check, so no DNS SAN matching the SNI is required.
TEST_P(QuicUpstreamUriSanIntegrationTest, SpiffeValidatorWithoutDnsSan) {
  setupUpstreamValidation(/*with_san_matcher=*/false, /*with_spiffe_validator=*/true);
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->close();
}

// Like TLS over TCP, a trusted CA alone does not check the server identity, so the handshake
// succeeds although no DNS SAN matches the SNI. Envoy warns about it at startup.
TEST_P(QuicUpstreamUriSanIntegrationTest, TrustedCaOnlyWithoutDnsSan) {
  setupUpstreamValidation(/*with_san_matcher=*/false);
  EXPECT_LOG_CONTAINS("warn", "HTTP/3 upstream TLS context validates the server certificate",
                      initialize());

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->close();
}

// auto_sni_san_validation requires a DNS SAN matching the SNI, so the handshake fails.
TEST_P(QuicUpstreamUriSanIntegrationTest, AutoSniSanValidationRequiresDnsSan) {
  setupUpstreamValidation(/*with_san_matcher=*/false, /*with_spiffe_validator=*/false,
                          /*with_auto_sni_san_validation=*/true);
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  codec_client_->close();
}

// The runtime guard restores the previous check of the SNI against a DNS SAN.
TEST_P(QuicUpstreamUriSanIntegrationTest, UriSanMatcherWithRuntimeGuardDisabled) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.quic_upstream_hostname_check_matches_tcp", "false");
  setupUpstreamValidation(/*with_san_matcher=*/true);
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  codec_client_->close();
}

} // namespace Quic
} // namespace Envoy
