#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "envoy/admin/v3/certs.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls.pb.validate.h"
#include "envoy/type/matcher/v3/string.pb.h"

#include "source/common/common/base64.h"
#include "source/common/crypto/utility.h"
#include "source/common/json/json_loader.h"
#include "source/common/secret/sds_api.h"
#include "source/common/ssl/ssl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stats/thread_local_store.h"
#include "source/common/tls/cert_validator/default_validator.h"
#include "source/common/tls/context_config_impl.h"
#include "source/common/tls/context_impl.h"
#include "source/common/tls/server_context_config_impl.h"
#include "source/common/tls/server_context_impl.h"
#include "source/common/tls/server_ssl_socket.h"
#include "source/common/tls/utility.h"

#include "test/common/tls/cert_validator/timed_cert_validator.h"
#include "test/common/tls/ocsp/test_data/good_ocsp_resp_info.h"
#include "test/common/tls/ssl_certs_test.h"
#include "test/common/tls/ssl_test_utility.h"
#include "test/common/tls/test_data/ca_cert_info.h"
#include "test/common/tls/test_data/fake_ca_cert_info.h"
#include "test/common/tls/test_data/no_san_cert_info.h"
#include "test/common/tls/test_data/san_dns3_cert_info.h"
#include "test/common/tls/test_data/san_dns_cert_info.h"
#include "test/common/tls/test_data/san_ip_cert_info.h"
#include "test/common/tls/test_data/selfsigned_cert_info.h"
#include "test/common/tls/test_data/unittest_cert_info.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/secret/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_join.h"
#include "gtest/gtest.h"
#include "openssl/bytestring.h"
#include "openssl/crypto.h"
#include "openssl/err.h"
#include "openssl/ssl.h"
#include "openssl/x509v3.h"

using Envoy::Protobuf::util::MessageDifferencer;
using testing::EndsWith;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

namespace {
const std::vector<std::string>& knownCipherSuites() {
  CONSTRUCT_ON_FIRST_USE(std::vector<std::string>, {"ECDHE-ECDSA-AES128-GCM-SHA256",
                                                    "ECDHE-RSA-AES128-GCM-SHA256",
                                                    "ECDHE-ECDSA-AES256-GCM-SHA384",
                                                    "ECDHE-RSA-AES256-GCM-SHA384",
                                                    "ECDHE-ECDSA-CHACHA20-POLY1305",
                                                    "ECDHE-RSA-CHACHA20-POLY1305",
                                                    "ECDHE-PSK-CHACHA20-POLY1305",
                                                    "ECDHE-ECDSA-AES128-SHA",
                                                    "ECDHE-RSA-AES128-SHA",
                                                    "ECDHE-PSK-AES128-CBC-SHA",
                                                    "ECDHE-ECDSA-AES256-SHA",
                                                    "ECDHE-RSA-AES256-SHA",
                                                    "ECDHE-PSK-AES256-CBC-SHA",
                                                    "AES128-GCM-SHA256",
                                                    "AES256-GCM-SHA384",
                                                    "AES128-SHA",
                                                    "PSK-AES128-CBC-SHA",
                                                    "AES256-SHA",
                                                    "PSK-AES256-CBC-SHA",
                                                    "DES-CBC3-SHA"});
}

} // namespace

class SslLibraryCipherSuiteSupport : public ::testing::TestWithParam<std::string> {};

INSTANTIATE_TEST_SUITE_P(CipherSuites, SslLibraryCipherSuiteSupport,
                         ::testing::ValuesIn(knownCipherSuites()));

// Tests for whether new cipher suites are added. When they are, they must be added to
// knownCipherSuites() so that this test can detect if they are removed in the future.
// OpenSSL: Not sure how useful this test under OpenSSL is: cipher suites
// change from version to version, and also depend on the system-wide config.
// This is going to be a test-fail-fest. Disabling for now.
BORINGSSL_TEST_F(SslLibraryCipherSuiteSupport, CipherSuitesNotAdded) {
  bssl::UniquePtr<SSL_CTX> ctx(SSL_CTX_new(TLS_method()));
  EXPECT_NE(0, SSL_CTX_set_strict_cipher_list(ctx.get(), "ALL"));

  std::vector<std::string> present_cipher_suites;
  for (const SSL_CIPHER* cipher : SSL_CTX_get_ciphers(ctx.get())) {
    present_cipher_suites.push_back(SSL_CIPHER_get_name(cipher));
  }
  EXPECT_THAT(present_cipher_suites, testing::IsSubsetOf(knownCipherSuites()));
}

// Test that no previously supported cipher suites were removed from the SSL library. If a cipher
// suite is removed, it must be added to the release notes as an incompatible change, because it can
// cause previously loadable configurations to no longer load if they reference the cipher suite.
// OpenSSL: Disabled for the same reason as the CipherSuitesNotAdded test above.
BORINGSSL_TEST_P(SslLibraryCipherSuiteSupport, CipherSuitesNotRemoved) {
  bssl::UniquePtr<SSL_CTX> ctx(SSL_CTX_new(TLS_method()));
  EXPECT_NE(0, SSL_CTX_set_strict_cipher_list(ctx.get(), GetParam().c_str()));
}

class SslContextImplTest : public SslCertsTest {
public:
  ABSL_MUST_USE_RESULT Cleanup cleanUpHelper(Envoy::Ssl::ClientContextSharedPtr& context) {
    return {[&manager = manager_, &context]() {
      if (context != nullptr) {
        manager.removeContext(context);
      }
    }};
  }
  ABSL_MUST_USE_RESULT Cleanup cleanUpHelper(Envoy::Ssl::ServerContextSharedPtr& context) {
    return {[&manager = manager_, &context]() {
      if (context != nullptr) {
        manager.removeContext(context);
      }
    }};
  }
  void loadConfig(ServerContextConfigImpl& cfg) {
    Envoy::Ssl::ServerContextSharedPtr server_ctx(
        THROW_OR_RETURN_VALUE(manager_.createSslServerContext(*store_.rootScope(), cfg, nullptr),
                              Ssl::ServerContextSharedPtr));
    auto cleanup = cleanUpHelper(server_ctx);
  }
  // Returns the contexts that the manager reports.
  std::vector<const Envoy::Ssl::Context*> managedContexts() {
    std::vector<const Envoy::Ssl::Context*> managed;
    manager_.iterateContexts([&managed](const Envoy::Ssl::Context& managed_context) {
      managed.push_back(&managed_context);
    });
    return managed;
  }

protected:
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  ContextManagerImpl manager_{server_factory_context_};
};

// The session context id binds resumption to the certificate validation configuration. Two contexts
// that differ only in the trust anchor produce different ids, and an identical configuration
// reproduces the same id.
TEST_F(SslContextImplTest, SessionContextIdReflectsValidationConfig) {
  auto session_context_id = [this](const std::string& trusted_ca) -> std::vector<uint8_t> {
    const std::string yaml = fmt::format(R"EOF(
common_tls_context:
  tls_certificates:
    certificate_chain:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_cert.pem"
    private_key:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_key.pem"
  validation_context:
    trusted_ca:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/{}"
require_client_certificate: true
)EOF",
                                         trusted_ca);
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
    auto config = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    Ssl::ServerContextSharedPtr context =
        *manager_.createSslServerContext(*store_.rootScope(), *config, nullptr);
    auto cleanup = cleanUpHelper(context);
    const absl::Span<const uint8_t> id =
        dynamic_cast<ServerContextImpl&>(*context).sessionContextId();
    return {id.begin(), id.end()};
  };

  const std::vector<uint8_t> id = session_context_id("ca_cert.pem");
  EXPECT_FALSE(id.empty());
  EXPECT_NE(id, session_context_id("intermediate_ca_cert.pem"));
  EXPECT_EQ(id, session_context_id("ca_cert.pem"));
}

// Requiring a client certificate changes the session context id, so that a session established
// without a client certificate cannot be resumed once a client certificate is required.
TEST_F(SslContextImplTest, SessionContextIdReflectsRequireClientCertificate) {
  auto session_context_id = [this](bool require_client_certificate) -> std::vector<uint8_t> {
    const std::string yaml = fmt::format(R"EOF(
common_tls_context:
  tls_certificates:
    certificate_chain:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_cert.pem"
    private_key:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_key.pem"
  validation_context:
    trusted_ca:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/ca_cert.pem"
require_client_certificate: {}
)EOF",
                                         require_client_certificate);
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
    auto config = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    Ssl::ServerContextSharedPtr context =
        *manager_.createSslServerContext(*store_.rootScope(), *config, nullptr);
    auto cleanup = cleanUpHelper(context);
    const absl::Span<const uint8_t> id =
        dynamic_cast<ServerContextImpl&>(*context).sessionContextId();
    return {id.begin(), id.end()};
  };

  const std::vector<uint8_t> id = session_context_id(true);
  EXPECT_FALSE(id.empty());
  EXPECT_NE(id, session_context_id(false));
  EXPECT_EQ(id, session_context_id(true));

  // With the runtime guard disabled, `require_client_certificate` isn't hashed.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_session_context_id_covers_client_validation", "false"}});
  EXPECT_EQ(session_context_id(true), session_context_id(false));
}

// If the certificate validator doesn't support session resumption, both stateless and stateful
// resumption are disabled, and the session context id is left empty so that QUIC refuses
// resumption too.
TEST_F(SslContextImplTest, SessionResumptionDisabledByCertValidator) {
  auto* factory = static_cast<TimedCertValidatorFactory*>(
      Registry::FactoryRegistry<CertValidatorFactory>::getFactory(
          "envoy.tls.cert_validator.timed_cert_validator"));
  ASSERT_NE(factory, nullptr);
  factory->resetForTest();

  const std::string yaml = R"EOF(
common_tls_context:
  tls_certificates:
    certificate_chain:
      filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
    private_key:
      filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  validation_context:
    trusted_ca:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
    custom_validator_config:
      name: "envoy.tls.cert_validator.timed_cert_validator"
require_client_certificate: true
session_ticket_keys:
  keys:
    filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);

  for (const bool supports_session_resumption : {true, false}) {
    factory->setSupportsSessionResumption(supports_session_resumption);
    auto config = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    Ssl::ServerContextSharedPtr context =
        *manager_.createSslServerContext(*store_.rootScope(), *config, nullptr);
    auto cleanup = cleanUpHelper(context);
    auto& server_context = dynamic_cast<ServerContextImpl&>(*context);
    EXPECT_EQ(supports_session_resumption, !server_context.sessionContextId().empty());
    for (const Ssl::TlsContext& ctx : server_context.getTlsContexts()) {
      EXPECT_EQ(supports_session_resumption,
                (SSL_CTX_get_options(ctx.ssl_ctx_.get()) & SSL_OP_NO_TICKET) == 0);
      EXPECT_EQ(supports_session_resumption,
                SSL_CTX_get_session_cache_mode(ctx.ssl_ctx_.get()) != SSL_SESS_CACHE_OFF);
    }
  }
  factory->resetForTest();
}

// Only server contexts count the selections of their certificates. Upstream client certificates are
// not part of the listener certificate statistics.
TEST_F(SslContextImplTest, CertificateSelectedCounterOnlyForServers) {
  const std::string yaml = R"EOF(
common_tls_context:
  tls_certificates:
    certificate_chain:
      filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
    private_key:
      filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), server_tls_context);
  auto server_config =
      *ServerContextConfigImpl::create(server_tls_context, factory_context_, {}, false);
  const std::string stat = absl::StrCat(
      "ssl.certificate.", server_config->tlsCertificates()[0].get().certificateName(), ".selected");

  Stats::TestUtil::TestStore store;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), client_tls_context);
  auto client_config = *ClientContextConfigImpl::create(client_tls_context, factory_context_);
  Envoy::Ssl::ClientContextSharedPtr client_context =
      *manager_.createSslClientContext(*store.rootScope(), *client_config);
  auto client_cleanup = cleanUpHelper(client_context);
  EXPECT_FALSE(store.findCounterByString(stat).has_value());

  Envoy::Ssl::ServerContextSharedPtr server_context =
      *manager_.createSslServerContext(*store.rootScope(), *server_config, nullptr);
  auto server_cleanup = cleanUpHelper(server_context);
  auto counter = store.findCounterByString(stat);
  ASSERT_TRUE(counter.has_value());
  EXPECT_EQ(0, counter->value());
}

#ifndef ENVOY_SSL_OPENSSL
// Uses BoringSSL-only ClientHello building and parsing APIs.
namespace {

// Builds a ClientHello body (starting at legacy_version) that lists ecdsa_secp256r1_sha256 first in
// signature_algorithms by default, like Java clients, and omits signature_algorithms if
// `signature_algorithms` is empty. `supported_versions` is the raw extension body, if any.
std::vector<uint8_t> buildClientHello(const std::vector<uint16_t>& cipher_suites,
                                      const std::optional<std::vector<uint8_t>>& supported_versions,
                                      const std::vector<uint16_t>& signature_algorithms =
                                          {SSL_SIGN_ECDSA_SECP256R1_SHA256,
                                           SSL_SIGN_RSA_PSS_RSAE_SHA256, SSL_SIGN_RSA_PKCS1_SHA256},
                                      uint16_t legacy_version = TLS1_2_VERSION) {
  bssl::ScopedCBB cbb;
  CBB ciphers, compression, extensions, ext, list;
  EXPECT_TRUE(CBB_init(cbb.get(), 128));
  EXPECT_TRUE(CBB_add_u16(cbb.get(), legacy_version));
  EXPECT_TRUE(CBB_add_zeros(cbb.get(), SSL3_RANDOM_SIZE));
  EXPECT_TRUE(CBB_add_u8(cbb.get(), 0)); // session_id
  EXPECT_TRUE(CBB_add_u16_length_prefixed(cbb.get(), &ciphers));
  for (const uint16_t cipher : cipher_suites) {
    EXPECT_TRUE(CBB_add_u16(&ciphers, cipher));
  }
  EXPECT_TRUE(CBB_add_u8_length_prefixed(cbb.get(), &compression));
  EXPECT_TRUE(CBB_add_u8(&compression, 0));
  EXPECT_TRUE(CBB_add_u16_length_prefixed(cbb.get(), &extensions));

  EXPECT_TRUE(CBB_add_u16(&extensions, TLSEXT_TYPE_supported_groups));
  EXPECT_TRUE(CBB_add_u16_length_prefixed(&extensions, &ext));
  EXPECT_TRUE(CBB_add_u16_length_prefixed(&ext, &list));
  EXPECT_TRUE(CBB_add_u16(&list, SSL_GROUP_X25519));
  EXPECT_TRUE(CBB_add_u16(&list, SSL_GROUP_SECP256R1));

  EXPECT_TRUE(CBB_add_u16(&extensions, TLSEXT_TYPE_ec_point_formats));
  EXPECT_TRUE(CBB_add_u16_length_prefixed(&extensions, &ext));
  EXPECT_TRUE(CBB_add_u8_length_prefixed(&ext, &list));
  EXPECT_TRUE(CBB_add_u8(&list, TLSEXT_ECPOINTFORMAT_uncompressed));

  if (!signature_algorithms.empty()) {
    EXPECT_TRUE(CBB_add_u16(&extensions, TLSEXT_TYPE_signature_algorithms));
    EXPECT_TRUE(CBB_add_u16_length_prefixed(&extensions, &ext));
    EXPECT_TRUE(CBB_add_u16_length_prefixed(&ext, &list));
    for (const uint16_t signature_algorithm : signature_algorithms) {
      EXPECT_TRUE(CBB_add_u16(&list, signature_algorithm));
    }
  }

  if (supported_versions.has_value()) {
    EXPECT_TRUE(CBB_add_u16(&extensions, TLSEXT_TYPE_supported_versions));
    EXPECT_TRUE(CBB_add_u16_length_prefixed(&extensions, &ext));
    EXPECT_TRUE(CBB_add_bytes(&ext, supported_versions->data(), supported_versions->size()));
  }

  uint8_t* data;
  size_t len;
  EXPECT_TRUE(CBB_finish(cbb.get(), &data, &len));
  std::vector<uint8_t> hello(data, data + len);
  OPENSSL_free(data);
  return hello;
}

} // namespace

// A TLS 1.2 client may send supported_versions without TLS 1.3 (RFC 8446 section 4.2.1). Such a
// client must only get the ECDSA certificate if it offers an ECDSA cipher suite.
TEST_F(SslContextImplTest, EcdsaCapabilitiesHonorSupportedVersionsContent) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"
  )EOF";
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto config = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  Ssl::ServerContextSharedPtr context =
      *manager_.createSslServerContext(*store_.rootScope(), *config, nullptr);
  auto cleanup = cleanUpHelper(context);
  const auto& server_context = dynamic_cast<ServerContextImpl&>(*context);

  bssl::UniquePtr<SSL_CTX> ssl_ctx(SSL_CTX_new(TLS_method()));
  bssl::UniquePtr<SSL> ssl(SSL_new(ssl_ctx.get()));
  const auto ecdsa_capable = [&](const std::vector<uint16_t>& cipher_suites,
                                 const std::optional<std::vector<uint8_t>>& supported_versions) {
    const std::vector<uint8_t> hello = buildClientHello(cipher_suites, supported_versions);
    SSL_CLIENT_HELLO client_hello;
    EXPECT_TRUE(SSL_parse_client_hello(ssl.get(), &client_hello, hello.data(), hello.size()));
    return !server_context.getClientEcdsaCapabilities(client_hello).empty();
  };

  constexpr uint16_t ecdhe_rsa = 0xc02f;   // ECDHE-RSA-AES128-GCM-SHA256
  constexpr uint16_t ecdhe_ecdsa = 0xc02b; // ECDHE-ECDSA-AES128-GCM-SHA256
  constexpr uint16_t tls13_aes = 0x1301;   // TLS_AES_128_GCM_SHA256
  const std::vector<uint8_t> tls12_only = {0x02, 0x03, 0x03};
  const std::vector<uint8_t> tls13_and_tls12 = {0x04, 0x03, 0x04, 0x03, 0x03};

  // TLS 1.2-only client: the TLS 1.2 checks apply.
  EXPECT_FALSE(ecdsa_capable({ecdhe_rsa}, tls12_only));
  EXPECT_TRUE(ecdsa_capable({ecdhe_ecdsa, ecdhe_rsa}, tls12_only));
  // TLS 1.3-capable client: signature_algorithms is enough.
  EXPECT_TRUE(ecdsa_capable({tls13_aes, ecdhe_rsa}, tls13_and_tls12));
  // No supported_versions extension.
  EXPECT_FALSE(ecdsa_capable({ecdhe_rsa}, std::nullopt));
  // Malformed supported_versions: wrong length prefix, then an odd number of version bytes.
  EXPECT_FALSE(ecdsa_capable({ecdhe_rsa}, std::vector<uint8_t>{0x04, 0x03, 0x03}));
  EXPECT_FALSE(ecdsa_capable({ecdhe_rsa}, std::vector<uint8_t>{0x03, 0x03, 0x03, 0x04}));

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_ecdsa_selection_check_supported_versions", "false"}});
  EXPECT_TRUE(ecdsa_capable({ecdhe_rsa}, tls12_only));
}

// The key types other than ECDSA that a client supports. A client that offers TLS 1.3 to a server
// that supports it tells them in the signature algorithms that it offers for TLS 1.3 handshake
// signatures. Any other client supports RSA if it offers an RSA cipher suite that the server
// enables, and an RSA signature algorithm or no signature_algorithms extension.
TEST_F(SslContextImplTest, ClientKeyTypes) {
  const auto create_server_context = [&](absl::string_view tls_params) {
    const std::string yaml = absl::StrCat(R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    tls_params:
      cipher_suites:
      - ECDHE-ECDSA-AES128-GCM-SHA256
      - ECDHE-RSA-AES128-GCM-SHA256
      - ECDHE-RSA-AES128-SHA
      - AES128-GCM-SHA256)EOF",
                                          tls_params);
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
    auto config = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    return *manager_.createSslServerContext(*store_.rootScope(), *config, nullptr);
  };
  Ssl::ServerContextSharedPtr context = create_server_context("");
  auto cleanup = cleanUpHelper(context);
  Ssl::ServerContextSharedPtr tls12_context =
      create_server_context("\n      tls_maximum_protocol_version: TLSv1_2");
  auto tls12_cleanup = cleanUpHelper(tls12_context);

  bssl::UniquePtr<SSL_CTX> ssl_ctx(SSL_CTX_new(TLS_method()));
  bssl::UniquePtr<SSL> ssl(SSL_new(ssl_ctx.get()));
  const auto key_types = [&](const Ssl::ServerContextSharedPtr& server_context,
                             const std::vector<uint16_t>& cipher_suites,
                             const std::optional<std::vector<uint8_t>>& supported_versions,
                             const std::vector<uint16_t>& signature_algorithms,
                             uint16_t legacy_version = TLS1_2_VERSION) {
    const std::vector<uint8_t> hello =
        buildClientHello(cipher_suites, supported_versions, signature_algorithms, legacy_version);
    SSL_CLIENT_HELLO client_hello;
    EXPECT_TRUE(SSL_parse_client_hello(ssl.get(), &client_hello, hello.data(), hello.size()));
    return dynamic_cast<ServerContextImpl&>(*server_context).getClientKeyTypes(client_hello);
  };

  constexpr uint16_t ecdhe_ecdsa = 0xc02b;      // ECDHE-ECDSA-AES128-GCM-SHA256
  constexpr uint16_t ecdhe_rsa = 0xc02f;        // ECDHE-RSA-AES128-GCM-SHA256
  constexpr uint16_t ecdhe_rsa_cbc = 0xc013;    // ECDHE-RSA-AES128-SHA
  constexpr uint16_t ecdhe_rsa_aes256 = 0xc030; // ECDHE-RSA-AES256-GCM-SHA384, not enabled
  constexpr uint16_t rsa = 0x009c;              // AES128-GCM-SHA256
  constexpr uint16_t tls13_aes = 0x1301;        // TLS_AES_128_GCM_SHA256
  const std::vector<uint8_t> tls12_only = {0x02, 0x03, 0x03};
  const std::vector<uint8_t> tls13_and_tls12 = {0x04, 0x03, 0x04, 0x03, 0x03};
  const std::vector<uint16_t> ecdsa_only = {SSL_SIGN_ECDSA_SECP256R1_SHA256};

  // TLS 1.3: PKCS#1 v1.5 and SHA-1 do not count, as TLS 1.3 does not use them for handshake
  // signatures, and neither do the cipher suites.
  EXPECT_THAT(
      key_types(context, {tls13_aes, ecdhe_rsa}, tls13_and_tls12,
                {SSL_SIGN_RSA_PKCS1_SHA256, SSL_SIGN_ECDSA_SHA1, SSL_SIGN_ECDSA_SECP384R1_SHA384,
                 SSL_SIGN_RSA_PSS_RSAE_SHA256, SSL_SIGN_ED25519, SSL_SIGN_RSA_PSS_RSAE_SHA384}),
      testing::ElementsAre(EVP_PKEY_RSA, EVP_PKEY_ED25519));
  EXPECT_THAT(key_types(context, {tls13_aes, ecdhe_rsa}, tls13_and_tls12,
                        {SSL_SIGN_RSA_PKCS1_SHA256, SSL_SIGN_ECDSA_SECP256R1_SHA256}),
              testing::IsEmpty());
  // TLS 1.3 requires signature_algorithms to authenticate with a certificate.
  EXPECT_THAT(key_types(context, {tls13_aes, ecdhe_rsa}, tls13_and_tls12, {}), testing::IsEmpty());

  // TLS 1.2: an RSA cipher suite is required.
  EXPECT_THAT(key_types(context, {ecdhe_rsa}, tls12_only, {SSL_SIGN_RSA_PSS_RSAE_SHA256}),
              testing::ElementsAre(EVP_PKEY_RSA));
  EXPECT_THAT(key_types(context, {ecdhe_rsa}, std::nullopt, {SSL_SIGN_RSA_PKCS1_SHA256}),
              testing::ElementsAre(EVP_PKEY_RSA));
  EXPECT_THAT(key_types(context, {ecdhe_ecdsa}, tls12_only, {SSL_SIGN_RSA_PSS_RSAE_SHA256}),
              testing::IsEmpty());
  EXPECT_THAT(key_types(context, {ecdhe_rsa_aes256}, tls12_only, {SSL_SIGN_RSA_PSS_RSAE_SHA256}),
              testing::IsEmpty());
  // An RSA key requires an RSA signature algorithm, which the TLS 1.3 code point of PKCS#1 v1.5 is
  // not, or no signature_algorithms extension, which implies SHA-1.
  EXPECT_THAT(key_types(context, {ecdhe_ecdsa, ecdhe_rsa}, tls12_only, ecdsa_only),
              testing::IsEmpty());
  EXPECT_THAT(key_types(context, {ecdhe_rsa}, tls12_only,
                        {SSL_SIGN_RSA_PKCS1_SHA256_LEGACY, SSL_SIGN_ECDSA_SECP256R1_SHA256}),
              testing::IsEmpty());
  EXPECT_THAT(key_types(context, {ecdhe_rsa}, tls12_only, {}), testing::ElementsAre(EVP_PKEY_RSA));
  // So does RSA key exchange, although it signs nothing.
  EXPECT_THAT(key_types(context, {ecdhe_ecdsa, rsa}, tls12_only, ecdsa_only), testing::IsEmpty());
  EXPECT_THAT(key_types(context, {rsa}, tls12_only, {SSL_SIGN_RSA_PSS_RSAE_SHA256}),
              testing::ElementsAre(EVP_PKEY_RSA));

  // Before TLS 1.2, signature_algorithms is not used, and TLS 1.2 cipher suites cannot be.
  EXPECT_THAT(key_types(context, {ecdhe_rsa_cbc}, std::nullopt, ecdsa_only, TLS1_VERSION),
              testing::ElementsAre(EVP_PKEY_RSA));
  EXPECT_THAT(key_types(context, {ecdhe_rsa}, std::nullopt, ecdsa_only, TLS1_VERSION),
              testing::IsEmpty());

  // A server that does not support TLS 1.3 uses the cipher suites of a client that offers it.
  EXPECT_THAT(key_types(tls12_context, {tls13_aes, ecdhe_rsa}, tls13_and_tls12,
                        {SSL_SIGN_RSA_PSS_RSAE_SHA256}),
              testing::ElementsAre(EVP_PKEY_RSA));
  EXPECT_THAT(
      key_types(tls12_context, {tls13_aes}, tls13_and_tls12, {SSL_SIGN_RSA_PSS_RSAE_SHA256}),
      testing::IsEmpty());
}
#endif // ENVOY_SSL_OPENSSL

TEST_F(SslContextImplTest, TestCipherSuites) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites: "-ALL:+[AES128-SHA|BOGUS1-SHA256]:BOGUS2-SHA:AES256-SHA"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  EXPECT_EQ(manager_.createSslClientContext(*store_.rootScope(), *cfg).status().message(),
            "Failed to initialize cipher suites "
            "-ALL:+[AES128-SHA|BOGUS1-SHA256]:BOGUS2-SHA:AES256-SHA. The following "
            "ciphers were rejected when tried individually: BOGUS1-SHA256, BOGUS2-SHA");
}

TEST_F(SslContextImplTest, ValidateSslConfCommands) {
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls;
  auto defaults = *ClientContextConfigImpl::create(tls, factory_context_);
  EXPECT_TRUE(defaults->sslConfCommands().empty());
  auto* command = tls.mutable_common_tls_context()->mutable_tls_params()->add_ssl_conf_commands();
  command->set_value("TLSv1.2");
#ifdef ENVOY_SSL_OPENSSL
  EXPECT_FALSE(ClientContextConfigImpl::create(tls, factory_context_).ok());
  command->set_name(std::string("MinProtocol") + '\0' + "suffix");
  EXPECT_FALSE(ClientContextConfigImpl::create(tls, factory_context_).ok());
  command->set_name("MinProtocol");
  command->set_value(std::string("TLSv1.2") + '\0' + "suffix");
  EXPECT_FALSE(ClientContextConfigImpl::create(tls, factory_context_).ok());
#else
  command->set_name("MinProtocol");
  EXPECT_EQ(ClientContextConfigImpl::create(tls, factory_context_).status().message(),
            "ssl_conf_commands requires an OpenSSL build");
#endif
}

#ifdef ENVOY_SSL_OPENSSL
TEST_F(SslContextImplTest, SslConfCommandsRejectCredentialAndTrustOverrides) {
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  TestUtility::loadFromYaml(R"EOF(
    common_tls_context:
      validation_context:
        match_typed_subject_alt_names:
        - san_type: DNS
          matcher:
            exact: server.example.com
      tls_params:
        ssl_conf_commands:
        - name: Groups
          value: P-256
  )EOF",
                            client);
  auto* common = client.mutable_common_tls_context();
  auto* params = common->mutable_tls_params();
  auto* command = params->add_ssl_conf_commands();
  command->set_name("VerifyCAFile");
  command->set_value(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  // The native command cannot supply the trusted CA required by a typed SAN matcher.
  EXPECT_FALSE(ClientContextConfigImpl::create(client, factory_context_).ok());

  common->mutable_validation_context()->mutable_trusted_ca()->set_filename(command->value());
  params->mutable_ssl_conf_commands()->RemoveLast();
  ASSERT_OK(ClientContextConfigImpl::create(client, factory_context_).status());
  command = params->add_ssl_conf_commands();
  command->set_value("sensitive-value");
  for (const auto* name : {"VerifyCAFile", "verifycapath", "VerifyCAStore", "VerifyMode",
                           "ChainCAFile", "ChainCAPath", "ChainCAStore", "Certificate",
                           "pRiVaTeKeY", "Options", "Protocol", "CipherString", "NoSuchCommand"}) {
    SCOPED_TRACE(name);
    command->set_name(name);
    EXPECT_EQ(ClientContextConfigImpl::create(client, factory_context_).status().message(),
              "Unsupported command in ssl_conf_commands[1]");
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server;
    *server.mutable_common_tls_context()->mutable_tls_params() = *params;
    EXPECT_EQ(
        ServerContextConfigImpl::create(server, factory_context_, {}, false).status().message(),
        "Unsupported command in ssl_conf_commands[1]");
  }
}

TEST_F(SslContextImplTest, SslConfCommandsRespectEffectiveProtocolBounds) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls;
  TestUtility::loadFromYaml(TestEnvironment::substitute(R"EOF(
    common_tls_context:
      tls_params:
        tls_maximum_protocol_version: TLSv1_3
        ssl_conf_commands:
        - name: MaxProtocol
          value: TLSv1.2
      tls_certificates:
      - certificate_chain:
          filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
        private_key:
          filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
        tls_params:
          tls_minimum_protocol_version: TLSv1_3
  )EOF"),
                            tls);
  auto create = [&]() {
    auto config = *ServerContextConfigImpl::create(tls, factory_context_, {}, false);
    return manager_.createSslServerContext(*store_.rootScope(), *config, nullptr);
  };
  EXPECT_THAT(create().status().message(), testing::HasSubstr("Per-certificate tls_params"));
  auto* params = tls.mutable_common_tls_context()->mutable_tls_params();
  params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  EXPECT_THAT(create().status().message(), testing::HasSubstr("ssl_conf_commands: effective min"));
  params->mutable_ssl_conf_commands(0)->set_value("None");
  auto context = create();
  ASSERT_OK(context.status());
  auto cleanup = cleanUpHelper(*context);
}

TEST_F(SslContextImplTest, RejectsInvalidSslConfCommandsWithoutExposingValues) {
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls;
  auto* params = tls.mutable_common_tls_context()->mutable_tls_params();
  auto* first = params->add_ssl_conf_commands();
  first->set_name("MinProtocol");
  first->set_value("TLSv1.2");
  auto* invalid = params->add_ssl_conf_commands();
  invalid->set_value("invalid-value");
  for (const auto* name : {"Groups", "Ciphersuites", "MaxProtocol", "SignatureAlgorithms"}) {
    invalid->set_name(name);
    auto config = ClientContextConfigImpl::create(tls, factory_context_);
    ASSERT_OK(config.status());
    EXPECT_EQ(manager_.createSslClientContext(*store_.rootScope(), **config).status().message(),
              "OpenSSL rejected ssl_conf_commands[1]")
        << name;
    EXPECT_EQ(0, ERR_peek_error());
  }
}

TEST_F(SslContextImplTest, SslConfCommandsPreserveOrderAndContextIsolation) {
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls;
  auto* params = tls.mutable_common_tls_context()->mutable_tls_params();
  params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  params->add_cipher_suites("ECDHE-RSA-AES256-GCM-SHA384");
  auto add = [params](const std::string& name, const std::string& value) {
    auto* command = params->add_ssl_conf_commands();
    command->set_name(name);
    command->set_value(value);
  };
  add("maxprotocol", "TLSv1.2");
  add("Curves", "P-256");
  add("SignatureAlgorithms", "rsa_pss_rsae_sha256");
  add("ClientSignatureAlgorithms", "rsa_pss_rsae_sha256");
  add("Ciphersuites", "TLS_AES_256_GCM_SHA384:TLS_AES_128_GCM_SHA256");
  add("MaxProtocol", "TLSv1.3");
  auto first_config = *ClientContextConfigImpl::create(tls, factory_context_);
  auto first = *manager_.createSslClientContext(*store_.rootScope(), *first_config);
  auto cleanup_first = cleanUpHelper(first);

  params->clear_ssl_conf_commands();
  add("Ciphersuites", "TLS_AES_128_GCM_SHA256");
  add("MaxProtocol", "TLSv1.2");
  auto second_config = *ClientContextConfigImpl::create(tls, factory_context_);
  auto second = *manager_.createSslClientContext(*store_.rootScope(), *second_config);
  auto cleanup_second = cleanUpHelper(second);

  auto suites = [](Ssl::ClientContext& context, uint16_t max_version) {
    auto ssl = *dynamic_cast<ContextImpl&>(context).newSsl(nullptr, nullptr);
    EXPECT_EQ(SSL_get_max_proto_version(ssl.get()), max_version);
    std::vector<std::string> result;
    for (const SSL_CIPHER* cipher : SSL_get_ciphers(ssl.get())) {
      result.emplace_back(SSL_CIPHER_get_name(cipher));
    }
    return result;
  };
  EXPECT_THAT(suites(*first, TLS1_3_VERSION),
              testing::ElementsAre("TLS_AES_256_GCM_SHA384", "TLS_AES_128_GCM_SHA256",
                                   "ECDHE-RSA-AES256-GCM-SHA384"));
  EXPECT_THAT(suites(*second, TLS1_2_VERSION),
              testing::ElementsAre("TLS_AES_128_GCM_SHA256", "ECDHE-RSA-AES256-GCM-SHA384"));
}
#endif

// Validates that multiple cipher-suites with the same contents are still equal
// after dedup.
TEST_F(SslContextImplTest, TestCipherSuitesDeduplication) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites: "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES128-GCM-SHA256"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context1;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context1);
  auto cfg1 = *ClientContextConfigImpl::create(tls_context1, factory_context_);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context2;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context2);
  auto cfg2 = *ClientContextConfigImpl::create(tls_context2, factory_context_);

  EXPECT_EQ(cfg1->cipherSuites(), "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES128-GCM-SHA256");
  EXPECT_EQ(cfg2->cipherSuites(), "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES128-GCM-SHA256");

  EXPECT_OK(manager_.createSslClientContext(*store_.rootScope(), *cfg1));
  EXPECT_OK(manager_.createSslClientContext(*store_.rootScope(), *cfg2));
}

// Validates that TLS contexts referencing identical CRL content share a single
// parsed CRL, rather than each holding its own multi-megabyte parsed copy.
TEST_F(SslContextImplTest, TestCrlSharedAcrossContexts) {
  const std::string yaml = R"EOF(
  common_tls_context:
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context1;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context1);
  auto cfg1 = *ClientContextConfigImpl::create(tls_context1, factory_context_);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context2;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context2);
  auto cfg2 = *ClientContextConfigImpl::create(tls_context2, factory_context_);

  auto ctx1 = *manager_.createSslClientContext(*store_.rootScope(), *cfg1);
  auto cleanup1 = cleanUpHelper(ctx1);
  auto ctx2 = *manager_.createSslClientContext(*store_.rootScope(), *cfg2);
  auto cleanup2 = cleanUpHelper(ctx2);
  ASSERT_NE(ctx1, nullptr);
  ASSERT_NE(ctx2, nullptr);

  // Both contexts reference the same CA and CRL content, so each is parsed and held once.
  auto crl_cache = getCrlCache(server_factory_context_.singletonManager());
  EXPECT_EQ(crl_cache->size(), 1);
  auto ca_cert_cache = getCaCertCache(server_factory_context_.singletonManager());
  EXPECT_EQ(ca_cert_cache->size(), 1);

  // A context with a different CA and CRL adds a second cache entry to each.
  const std::string other_yaml = R"EOF(
  common_tls_context:
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/intermediate_ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/intermediate_ca_cert.crl"
  )EOF";
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context3;
  TestUtility::loadFromYaml(TestEnvironment::substitute(other_yaml), tls_context3);
  auto cfg3 = *ClientContextConfigImpl::create(tls_context3, factory_context_);
  auto ctx3 = *manager_.createSslClientContext(*store_.rootScope(), *cfg3);
  auto cleanup3 = cleanUpHelper(ctx3);
  ASSERT_NE(ctx3, nullptr);
  EXPECT_EQ(crl_cache->size(), 2);
  EXPECT_EQ(ca_cert_cache->size(), 2);
}

// Validates the lifetime of a CRL shared between two TLS contexts: deleting one
// context leaves the CRL valid and still enforced for the other, and tearing
// down both contexts is safe. Primarily intended to run under ASAN/TSAN to catch
// lifetime regressions in the shared-CRL handling.
TEST_F(SslContextImplTest, TestCrlSharedContextLifetime) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
  require_client_certificate: true
  )EOF";

  auto make_factory = [&]() {
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
    auto cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    return *ServerSslSocketFactory::create(std::move(cfg), manager_, *store_.rootScope());
  };

  auto factory_a = make_factory();
  auto factory_b = make_factory();

  // Both contexts reference the same CRL content, so it is parsed and held once.
  auto crl_cache = getCrlCache(server_factory_context_.singletonManager());
  EXPECT_EQ(crl_cache->size(), 1);

  // A client certificate that ca_cert.crl revokes.
  bssl::UniquePtr<X509> revoked_cert = readCertFromFile(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));

  // Confirms the given context still enforces revocation through the shared CRL.
  auto expect_revocation_enforced = [&](ServerSslSocketFactory& factory) {
    Network::TransportSocketPtr socket = factory.createDownstreamTransportSocket();
    SSL_CTX* ssl_ctx = extractSslCtx(socket.get());
    bssl::UniquePtr<X509_STORE_CTX> store_ctx(X509_STORE_CTX_new());
    ASSERT_TRUE(X509_STORE_CTX_init(store_ctx.get(), SSL_CTX_get_cert_store(ssl_ctx),
                                    revoked_cert.get(), nullptr));
    EXPECT_EQ(X509_verify_cert(store_ctx.get()), 0);
    EXPECT_EQ(X509_STORE_CTX_get_error(store_ctx.get()), X509_V_ERR_CERT_REVOKED);
  };

  expect_revocation_enforced(*factory_b);

  // Delete one context; destroying the factory removes its context. The shared
  // CRL must remain valid and enforced for the surviving context.
  factory_a.reset();
  EXPECT_EQ(crl_cache->size(), 1);
  expect_revocation_enforced(*factory_b);

  // Delete the second context; the cache entry is released with no crash.
  factory_b.reset();
  EXPECT_EQ(crl_cache->size(), 0);
}

// Validates that TLS contexts referencing identical certificate and key content
// share a single parsed certificate chain and a single parsed private key, rather
// than each re-parsing the PEM, when the cache is enabled.
TEST_F(SslContextImplTest, TestClientCertAndKeySharedAcrossContexts) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context1;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context1);
  auto cfg1 = *ClientContextConfigImpl::create(tls_context1, factory_context_);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context2;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context2);
  auto cfg2 = *ClientContextConfigImpl::create(tls_context2, factory_context_);

  auto ctx1 = *manager_.createSslClientContext(*store_.rootScope(), *cfg1);
  auto cleanup1 = cleanUpHelper(ctx1);
  auto ctx2 = *manager_.createSslClientContext(*store_.rootScope(), *cfg2);
  auto cleanup2 = cleanUpHelper(ctx2);
  ASSERT_NE(ctx1, nullptr);
  ASSERT_NE(ctx2, nullptr);

  auto cert_chain_cache = getCertChainCache(server_factory_context_.singletonManager());
  auto private_key_cache = getPrivateKeyCache(server_factory_context_.singletonManager());
  EXPECT_EQ(cert_chain_cache->size(), 1);
  EXPECT_EQ(private_key_cache->size(), 1);

  // A context with a different certificate and key adds a second entry to each.
  const std::string other_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
  )EOF";
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context3;
  TestUtility::loadFromYaml(TestEnvironment::substitute(other_yaml), tls_context3);
  auto cfg3 = *ClientContextConfigImpl::create(tls_context3, factory_context_);
  auto ctx3 = *manager_.createSslClientContext(*store_.rootScope(), *cfg3);
  auto cleanup3 = cleanUpHelper(ctx3);
  ASSERT_NE(ctx3, nullptr);
  EXPECT_EQ(cert_chain_cache->size(), 2);
  EXPECT_EQ(private_key_cache->size(), 2);
}

// With the runtime guard disabled, the certificate chain and private key are parsed per context
// while the CA and CRL caches are still used.
TEST_F(SslContextImplTest, TestClientCertAndKeyNotSharedWhenDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.cache_parsed_tls_certificates", "false"}});
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context1;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context1);
  auto cfg1 = *ClientContextConfigImpl::create(tls_context1, factory_context_);
  auto ctx1 = *manager_.createSslClientContext(*store_.rootScope(), *cfg1);
  auto cleanup1 = cleanUpHelper(ctx1);
  ASSERT_NE(ctx1, nullptr);

  EXPECT_EQ(getCertChainCache(server_factory_context_.singletonManager())->size(), 0);
  EXPECT_EQ(getPrivateKeyCache(server_factory_context_.singletonManager())->size(), 0);
  EXPECT_EQ(getCaCertCache(server_factory_context_.singletonManager())->size(), 1);
  EXPECT_EQ(getCrlCache(server_factory_context_.singletonManager())->size(), 1);
}

// Validates the lifetime of certificate and key material shared between two TLS
// contexts: tearing down one context leaves the shared material valid for the
// other, and destroying both releases the cache entries. Primarily intended to
// run under ASAN/TSAN.
TEST_F(SslContextImplTest, TestClientCertAndKeySharedContextLifetime) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context1;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context1);
  auto cfg1 = *ClientContextConfigImpl::create(tls_context1, factory_context_);
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context2;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context2);
  auto cfg2 = *ClientContextConfigImpl::create(tls_context2, factory_context_);

  auto ctx1 = *manager_.createSslClientContext(*store_.rootScope(), *cfg1);
  auto ctx2 = *manager_.createSslClientContext(*store_.rootScope(), *cfg2);
  ASSERT_NE(ctx1, nullptr);
  ASSERT_NE(ctx2, nullptr);

  auto cert_chain_cache = getCertChainCache(server_factory_context_.singletonManager());
  auto private_key_cache = getPrivateKeyCache(server_factory_context_.singletonManager());
  EXPECT_EQ(cert_chain_cache->size(), 1);
  EXPECT_EQ(private_key_cache->size(), 1);

  // Destroying one context must leave the shared material valid for the other.
  manager_.removeContext(ctx1);
  ctx1.reset();
  EXPECT_EQ(cert_chain_cache->size(), 1);
  EXPECT_EQ(private_key_cache->size(), 1);

  // Destroying the second releases the cache entries with no crash.
  manager_.removeContext(ctx2);
  ctx2.reset();
  EXPECT_EQ(cert_chain_cache->size(), 0);
  EXPECT_EQ(private_key_cache->size(), 0);
}

// A certificate chain that carries an intermediate is parsed once and shared through the cache: the
// leaf is installed and each intermediate is added to the context. Covers the cached
// multi-certificate chain path.
TEST_F(SslContextImplTest, TestClientCertChainWithIntermediateShared) {
  // Build a leaf-plus-intermediate chain from two existing single certificates.
  const std::string leaf = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"));
  const std::string intermediate = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  const std::string chain_path =
      TestEnvironment::writeStringToFileForTest("chain_with_intermediate.pem", leaf + intermediate);

  const std::string yaml = fmt::format(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{}"
      private_key:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_key.pem"
  )EOF",
                                       chain_path);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  auto ctx = *manager_.createSslClientContext(*store_.rootScope(), *cfg);
  auto cleanup = cleanUpHelper(ctx);
  ASSERT_NE(ctx, nullptr);

  // The leaf plus its intermediate is held as a single shared cache entry.
  EXPECT_EQ(getCertChainCache(server_factory_context_.singletonManager())->size(), 1);
}

// A certificate chain that fails to parse surfaces an error through the cached path and is not
// cached. Covers the cert chain cache getOrCreate parse failure and its propagation.
TEST_F(SslContextImplTest, TestCachedCertChainParseErrorSurfaces) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        inline_string: "not a valid certificate"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  )EOF";
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  auto context_or_error = manager_.createSslClientContext(*store_.rootScope(), *cfg);
  EXPECT_FALSE(context_or_error.ok());
  EXPECT_NE(context_or_error.status().message().find("Failed to load certificate chain"),
            std::string::npos);
  EXPECT_EQ(getCertChainCache(server_factory_context_.singletonManager())->size(), 0);
}

// A private key that fails to parse surfaces an error through the cached path and is not cached.
// Covers the private key cache getOrCreate parse failure and its propagation.
TEST_F(SslContextImplTest, TestCachedPrivateKeyParseErrorSurfaces) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        inline_string: "not a valid private key"
  )EOF";
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  auto context_or_error = manager_.createSslClientContext(*store_.rootScope(), *cfg);
  EXPECT_FALSE(context_or_error.ok());
  EXPECT_NE(context_or_error.status().message().find("Failed to load private key"),
            std::string::npos);
  EXPECT_EQ(getPrivateKeyCache(server_factory_context_.singletonManager())->size(), 0);
}

// A private key that parses but does not match the certificate is rejected through the cached path.
// Covers the SSL_CTX_use_PrivateKey failure branch in the cached private key load.
TEST_F(SslContextImplTest, TestCachedPrivateKeyMismatchSurfaces) {
  // A valid certificate paired with a valid but unrelated private key.
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
  )EOF";
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  auto context_or_error = manager_.createSslClientContext(*store_.rootScope(), *cfg);
  EXPECT_FALSE(context_or_error.ok());
  EXPECT_NE(context_or_error.status().message().find("Failed to load private key"),
            std::string::npos);
}

// Envoy's default cipher preference is server's.
TEST_F(SslContextImplTest, TestServerCipherPreference) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).value();
  ASSERT_FALSE(cfg.get()->preferClientCiphers());

  auto socket_factory = *Extensions::TransportSockets::Tls::ServerSslSocketFactory::create(
      std::move(cfg), manager_, *store_.rootScope());
  std::unique_ptr<Network::TransportSocket> socket =
      socket_factory->createDownstreamTransportSocket();
  SSL_CTX* ssl_ctx = extractSslCtx(socket.get());

  EXPECT_TRUE(SSL_CTX_get_options(ssl_ctx) & SSL_OP_CIPHER_SERVER_PREFERENCE);
}

TEST_F(SslContextImplTest, TestPreferClientCiphers) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  prefer_client_ciphers: true
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).value();
  ASSERT_TRUE(cfg.get()->preferClientCiphers());

  auto socket_factory = *Extensions::TransportSockets::Tls::ServerSslSocketFactory::create(
      std::move(cfg), manager_, *store_.rootScope());
  std::unique_ptr<Network::TransportSocket> socket =
      socket_factory->createDownstreamTransportSocket();
  SSL_CTX* ssl_ctx = extractSslCtx(socket.get());

  EXPECT_FALSE(SSL_CTX_get_options(ssl_ctx) & SSL_OP_CIPHER_SERVER_PREFERENCE);
}

TEST_F(SslContextImplTest, TestExpiringCert) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
 )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);

  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(context);
  // Calculate the days until test cert expires
  auto cert_expiry = TestUtility::parseTime(TEST_UNITTEST_CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT");
  int64_t days_until_expiry =
      absl::ToInt64Hours(cert_expiry - absl::FromChrono(time_system_.systemTime())) / 24;
  EXPECT_EQ(context->daysUntilFirstCertExpires().value(), days_until_expiry);
}

TEST_F(SslContextImplTest, TestExpiredCert) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/expired_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/expired_key.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(context);
  EXPECT_EQ(std::nullopt, context->daysUntilFirstCertExpires());
}

// Validate that when the context is updated, the daysUntilFirstCertExpires returns the current
// context value.
TEST_F(SslContextImplTest, TestContextUpdate) {
  const std::string expired_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/expired_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/expired_key.pem"
)EOF";

  // Validate that daysUntilFirstCertExpires returns correctly when single context is available.
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(expired_yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  EXPECT_EQ(manager_.daysUntilFirstCertExpires(), std::nullopt);

  const std::string expiring_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
 )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext expiring_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(expiring_yaml), expiring_context);

  auto expirng_cfg = *ClientContextConfigImpl::create(expiring_context, factory_context_);

  Envoy::Ssl::ClientContextSharedPtr new_context(
      *manager_.createSslClientContext(*store_.rootScope(), *expirng_cfg));
  manager_.removeContext(context);

  // Validate that when the context is updated, daysUntilFirstCertExpires reflects the current
  // context expiry.
  auto cert_expiry = TestUtility::parseTime(TEST_UNITTEST_CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT");
  int64_t days_until_expiry =
      absl::ToInt64Hours(cert_expiry - absl::FromChrono(time_system_.systemTime())) / 24;
  EXPECT_EQ(new_context->daysUntilFirstCertExpires().value(), days_until_expiry);
  EXPECT_EQ(manager_.daysUntilFirstCertExpires().value(), days_until_expiry);

  // Update the context again and validate daysUntilFirstCertExpires still reflects the current
  // expiry.
  Envoy::Ssl::ClientContextSharedPtr updated_context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  manager_.removeContext(new_context);
  auto cleanup = cleanUpHelper(updated_context);

  EXPECT_EQ(updated_context->daysUntilFirstCertExpires(), std::nullopt);
  EXPECT_EQ(manager_.daysUntilFirstCertExpires(), std::nullopt);
}

// A context that is built outside of the manager is managed from addContext() to removeContext().
TEST_F(SslContextImplTest, AddedContextIsManagedUntilRemoved) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  Envoy::Ssl::ContextSharedPtr context = *ServerContextImpl::create(
      *store_.rootScope(), *server_context_config, server_factory_context_, nullptr);

  manager_.addContext(context);
  EXPECT_THAT(managedContexts(), testing::ElementsAre(context.get()));
  auto cert_expiry = TestUtility::parseTime(TEST_UNITTEST_CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT");
  const uint32_t days_until_expiry = 30;
  time_system_.setSystemTime(absl::ToChronoTime(cert_expiry - absl::Hours(24 * days_until_expiry)));
  EXPECT_EQ(manager_.daysUntilFirstCertExpires().value(), days_until_expiry);

  manager_.removeContext(context);
  EXPECT_THAT(managedContexts(), testing::IsEmpty());
}

// A null context is ignored, so registering one twice reports no context.
TEST_F(SslContextImplTest, AddedNullContextIsIgnored) {
  manager_.addContext(nullptr);
  manager_.addContext(nullptr);
  EXPECT_THAT(managedContexts(), testing::IsEmpty());
}

TEST_F(SslContextImplTest, TestGetCertInformation) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);

  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(context);

  // This is similar to the hack above, but right now we generate the ca_cert and it expires in 15
  // days only in the first second that it's valid. We will partially match for up until Days until
  // Expiration: 1.
  // For the cert_chain, it is dynamically created when we run_envoy_test.sh which changes the
  // serial number with
  // every build. For cert_chain output, we check only for the certificate path.
  std::string ca_cert_json = absl::StrCat(R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem",
 "serial_number": ")EOF",
                                          TEST_NO_SAN_CERT_SERIAL, R"EOF(",
 "subject_alt_names": [],
 }
)EOF");

  std::string cert_chain_json = R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem",
 }
)EOF";

  std::string ca_cert_partial_output(TestEnvironment::substitute(ca_cert_json));
  std::string cert_chain_partial_output(TestEnvironment::substitute(cert_chain_json));
  envoy::admin::v3::CertificateDetails certificate_details, cert_chain_details;
  TestUtility::loadFromJson(ca_cert_partial_output, certificate_details);
  TestUtility::loadFromJson(cert_chain_partial_output, cert_chain_details);

  MessageDifferencer message_differencer;
  message_differencer.set_scope(MessageDifferencer::Scope::PARTIAL);
  EXPECT_TRUE(
      message_differencer.Compare(certificate_details, *context->getCaCertInformation()[0]));
  EXPECT_TRUE(
      message_differencer.Compare(cert_chain_details, *context->getCertChainInformation()[0]));
}

// The /certs admin output names the certificates as their stats do.
TEST_F(SslContextImplTest, TestGetCertInformationName) {
  for (const bool configured_names : {true, false}) {
    SCOPED_TRACE(configured_names);
    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(R"EOF(
  common_tls_context:
    tls_certificates:
      name: client_cert
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      name: server_ca
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF"),
                              tls_context);
    if (!configured_names) {
      tls_context.mutable_common_tls_context()->mutable_tls_certificates(0)->clear_name();
      tls_context.mutable_common_tls_context()->mutable_validation_context()->clear_name();
    }
    auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
    const std::string cert_name = cfg->tlsCertificates()[0].get().certificateName();
    const std::string ca_cert_name = cfg->certificateValidationContext()->caCertName();
    if (configured_names) {
      EXPECT_EQ("client_cert", cert_name);
      EXPECT_EQ("server_ca", ca_cert_name);
    }

    Envoy::Ssl::ClientContextSharedPtr context(
        *manager_.createSslClientContext(*store_.rootScope(), *cfg));
    auto cleanup = cleanUpHelper(context);
    ASSERT_EQ(1, context->getCaCertInformation().size());
    EXPECT_EQ(ca_cert_name, context->getCaCertInformation()[0]->name());
    ASSERT_EQ(1, context->getCertChainInformation().size());
    EXPECT_EQ(cert_name, context->getCertChainInformation()[0]->name());
  }
}

TEST_F(SslContextImplTest, TestGetCertInformationWithSAN) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_cert.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);

  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(context);
  std::string ca_cert_json = absl::StrCat(R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/san_dns3_cert.pem",
 "serial_number": ")EOF",
                                          TEST_SAN_DNS3_CERT_SERIAL, R"EOF(",
 "subject_alt_names": [
  {
   "dns": "server1.example.com"
  }
 ]
 }
)EOF");

  std::string cert_chain_json = R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem",
 }
)EOF";

  // This is similar to the hack above, but right now we generate the ca_cert and it expires in 15
  // days only in the first second that it's valid. We will partially match for up until Days until
  // Expiration: 1.
  // For the cert_chain, it is dynamically created when we run_envoy_test.sh which changes the
  // serial number with
  // every build. For cert_chain output, we check only for the certificate path.
  std::string ca_cert_partial_output(TestEnvironment::substitute(ca_cert_json));
  std::string cert_chain_partial_output(TestEnvironment::substitute(cert_chain_json));
  envoy::admin::v3::CertificateDetails certificate_details, cert_chain_details;
  TestUtility::loadFromJson(ca_cert_partial_output, certificate_details);
  TestUtility::loadFromJson(cert_chain_partial_output, cert_chain_details);

  MessageDifferencer message_differencer;
  message_differencer.set_scope(MessageDifferencer::Scope::PARTIAL);
  EXPECT_TRUE(
      message_differencer.Compare(certificate_details, *context->getCaCertInformation()[0]));
  EXPECT_TRUE(
      message_differencer.Compare(cert_chain_details, *context->getCertChainInformation()[0]));
}

TEST_F(SslContextImplTest, TestGetCertInformationWithIPSAN) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_ip_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_ip_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_ip_cert.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);

  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(context);
  std::string ca_cert_json = absl::StrCat(R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/san_ip_cert.pem",
 "serial_number": ")EOF",
                                          TEST_SAN_IP_CERT_SERIAL, R"EOF(",
 "subject_alt_names": [
  {
   "ip_address": "1.1.1.1"
  }
 ]
 }
)EOF");

  std::string cert_chain_json = R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/san_ip_chain.pem",
 }
)EOF";

  // This is similar to the hack above, but right now we generate the ca_cert and it expires in 15
  // days only in the first second that it's valid. We will partially match for up until Days until
  // Expiration: 1.
  // For the cert_chain, it is dynamically created when we run_envoy_test.sh which changes the
  // serial number with
  // every build. For cert_chain output, we check only for the certificate path.
  std::string ca_cert_partial_output(TestEnvironment::substitute(ca_cert_json));
  std::string cert_chain_partial_output(TestEnvironment::substitute(cert_chain_json));
  envoy::admin::v3::CertificateDetails certificate_details, cert_chain_details;
  TestUtility::loadFromJson(ca_cert_partial_output, certificate_details);
  TestUtility::loadFromJson(cert_chain_partial_output, cert_chain_details);

  MessageDifferencer message_differencer;
  message_differencer.set_scope(MessageDifferencer::Scope::PARTIAL);
  EXPECT_TRUE(
      message_differencer.Compare(certificate_details, *context->getCaCertInformation()[0]));
  EXPECT_TRUE(
      message_differencer.Compare(cert_chain_details, *context->getCertChainInformation()[0]));
}

std::string convertTimeCertInfoToCertDetails(std::string cert_info_time) {
  return TestUtility::convertTime(cert_info_time, "%b %e %H:%M:%S %Y GMT", "%Y-%m-%dT%H:%M:%SZ");
}

TEST_F(SslContextImplTest, TestGetCertInformationWithExpiration) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_cert.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);

  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(context);

  std::string ca_cert_json =
      absl::StrCat(R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/san_dns3_cert.pem",
 "serial_number": ")EOF",
                   TEST_SAN_DNS3_CERT_SERIAL, R"EOF(",
 "subject_alt_names": [
  {
   "dns": "server1.example.com"
  }
 ],
 "valid_from": ")EOF",
                   convertTimeCertInfoToCertDetails(TEST_SAN_DNS3_CERT_NOT_BEFORE), R"EOF(",
 "expiration_time": ")EOF",
                   convertTimeCertInfoToCertDetails(TEST_SAN_DNS3_CERT_NOT_AFTER), R"EOF("
 }
)EOF");

  const std::string ca_cert_partial_output(TestEnvironment::substitute(ca_cert_json));
  envoy::admin::v3::CertificateDetails certificate_details;
  TestUtility::loadFromJson(ca_cert_partial_output, certificate_details);

  MessageDifferencer message_differencer;
  message_differencer.set_scope(MessageDifferencer::Scope::PARTIAL);
  EXPECT_TRUE(
      message_differencer.Compare(certificate_details, *context->getCaCertInformation()[0]));
}

TEST_F(SslContextImplTest, TestNoCert) {
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext config;
  auto cfg = *ClientContextConfigImpl::create(config, factory_context_);
  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(context);
  EXPECT_TRUE(context->getCaCertInformation().empty());
  EXPECT_TRUE(context->getCertChainInformation().empty());
}

TEST_F(SslContextImplTest, TestGetCertInformationWithMultipleCaCerts) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_certificates.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);

  Envoy::Ssl::ClientContextSharedPtr context(
      *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(context);

  auto ca_certs = context->getCaCertInformation();
  ASSERT_EQ(2, ca_certs.size());

  // The bundle is fake_ca + ca, so the first entry should be fake_ca_cert and the second ca_cert.
  std::string fake_ca_json = absl::StrCat(R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/ca_certificates.pem",
 "serial_number": ")EOF",
                                          TEST_FAKE_CA_CERT_SERIAL, R"EOF(",
 "subject_alt_names": []
 }
)EOF");

  std::string ca_json = absl::StrCat(R"EOF({
 "path": "{{ test_rundir }}/test/common/tls/test_data/ca_certificates.pem",
 "serial_number": ")EOF",
                                     TEST_CA_CERT_SERIAL, R"EOF(",
 "subject_alt_names": []
 }
)EOF");

  envoy::admin::v3::CertificateDetails fake_ca_details, ca_details;
  TestUtility::loadFromJson(TestEnvironment::substitute(fake_ca_json), fake_ca_details);
  TestUtility::loadFromJson(TestEnvironment::substitute(ca_json), ca_details);

  MessageDifferencer message_differencer;
  message_differencer.set_scope(MessageDifferencer::Scope::PARTIAL);
  EXPECT_TRUE(message_differencer.Compare(fake_ca_details, *ca_certs[0]));
  EXPECT_TRUE(message_differencer.Compare(ca_details, *ca_certs[1]));
}

// Multiple RSA certificates with the same exact DNS SAN are allowed.
TEST_F(SslContextImplTest, DuplicateRsaCertSameExactDNSSan) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_NO_THROW(loadConfig(*server_context_config));
}

// Multiple RSA certificates with the same wildcard DNS SAN are allowed.
TEST_F(SslContextImplTest, DuplicateRsaCertSameWildcardDNSSan) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_1_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_NO_THROW(loadConfig(*server_context_config));
}

// Multiple RSA certificates with different exact DNS SAN are acceptable.
TEST_F(SslContextImplTest, AcceptableMultipleRsaCerts) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_2_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_NO_THROW(loadConfig(*server_context_config));
}

// Multiple ECDSA certificates with the same exact DNS SAN are allowed.
TEST_F(SslContextImplTest, DuplicateEcdsaCert) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned2_ecdsa_p256_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_NO_THROW(loadConfig(*server_context_config));
}

// Multiple ECDSA certificates with different DNS SAN are acceptable.
TEST_F(SslContextImplTest, AcceptableMultipleEcdsaCerts) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_2_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_NO_THROW(loadConfig(*server_context_config));
}

// One cert which contains one of the SAN values in the CN is acceptable, because CN is not used if
// SANs are present.
TEST_F(SslContextImplTest, CertDuplicatedSansAndCN) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  // san_multiple_dns_1_cert's CN: server1.example.com
  // san_multiple_dns_1_cert's SAN: DNS.1 = *.example.com DNS.2 = server1.example.com
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_1_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_NO_THROW(loadConfig(*server_context_config));
}

// Multiple certificates with duplicated CN is acceptable, because CN is not used if SANs are
// present.
TEST_F(SslContextImplTest, MultipleCertsSansAndCN) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  // no_san_cn_cert's CN: server1.example.com
  // san_wildcard_dns_cert's CN: server1.example.com
  // san_wildcard_dns_cert's SAN: DNS.1 = *.example.com
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cn_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cn_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_wildcard_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_wildcard_dns_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_NO_THROW(loadConfig(*server_context_config));
}

// Certificates with no subject CN and no SANs are rejected.
TEST_F(SslContextImplTest, MustHaveSubjectOrSAN) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_subject_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_subject_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_EQ(manager_.createSslServerContext(*store_.rootScope(), *server_context_config, nullptr)
                .status()
                .message(),
            "Invalid TLS context has neither subject CN nor SAN names");
}

// A private key whose type differs from the certificate's is rejected rather than accepted
// alongside it.
TEST_F(SslContextImplTest, MismatchedCertificateAndPrivateKeyType) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_THAT(manager_.createSslServerContext(*store_.rootScope(), *server_context_config, nullptr)
                  .status()
                  .message(),
              testing::HasSubstr("Failed to load private key from "));
}

class SslServerContextImplOcspTest : public SslContextImplTest {
public:
  Envoy::Ssl::ServerContextSharedPtr loadConfig(ServerContextConfigImpl& cfg) {
    return THROW_OR_RETURN_VALUE(manager_.createSslServerContext(*store_.rootScope(), cfg, nullptr),
                                 Ssl::ServerContextSharedPtr);
  }

  Envoy::Ssl::ServerContextSharedPtr loadConfigYaml(const std::string& yaml) {
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
    auto cfg = THROW_OR_RETURN_VALUE(
        ServerContextConfigImpl::create(tls_context, factory_context_, {}, false),
        std::unique_ptr<ServerContextConfigImpl>);
    return loadConfig(*cfg);
  }
};

TEST_F(SslServerContextImplOcspTest, TestFilenameOcspStapleConfigLoads) {
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der"
  ocsp_staple_policy: must_staple
  )EOF";
  auto context = loadConfigYaml(tls_context_yaml);
  auto cleanup = cleanUpHelper(context);
}

TEST_F(SslServerContextImplOcspTest, TestInlineBytesOcspStapleConfigLoads) {
  auto der_response = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der"));
  auto base64_response = Base64::encode(der_response.c_str(), der_response.length(), true);
  const std::string tls_context_yaml = fmt::format(R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{{{ test_rundir }}}}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{{{ test_rundir }}}}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
       inline_bytes: "{}"
  ocsp_staple_policy: must_staple
  )EOF",
                                                   base64_response);

  auto context = loadConfigYaml(tls_context_yaml);
  auto cleanup = cleanUpHelper(context);
}

TEST_F(SslServerContextImplOcspTest, TestInlineStringOcspStapleConfigFails) {
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
       inline_string: "abcd"
  ocsp_staple_policy: must_staple
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(tls_context_yaml), EnvoyException,
                            "OCSP staple cannot be provided via inline_string");
}

TEST_F(SslServerContextImplOcspTest, TestMismatchedOcspStapleConfigFails) {
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der"
  ocsp_staple_policy: must_staple
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(tls_context_yaml), EnvoyException,
                            "OCSP response does not match its TLS certificate");
}

TEST_F(SslServerContextImplOcspTest, TestStaplingRequiredWithoutStapleConfigFails) {
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
  ocsp_staple_policy: must_staple
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(tls_context_yaml), EnvoyException,
                            "Required OCSP response is missing from TLS context");
}

TEST_F(SslServerContextImplOcspTest, TestUnsuccessfulOcspResponseConfigFails) {
  std::vector<uint8_t> data = {
      // SEQUENCE
      0x30,
      3,
      // OcspResponseStatus - InternalError
      0xau,
      1,
      2,
      // no response bytes
  };
  std::string der_response(data.begin(), data.end());
  auto base64_response = Base64::encode(der_response.c_str(), der_response.length(), true);
  const std::string tls_context_yaml = fmt::format(R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{{{ test_rundir }}}}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{{{ test_rundir }}}}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
       inline_bytes: "{}"
  ocsp_staple_policy: must_staple
  )EOF",
                                                   base64_response);

  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(tls_context_yaml), EnvoyException,
                            "OCSP response was unsuccessful");
}

TEST_F(SslServerContextImplOcspTest, TestMustStapleCertWithoutStapleConfigFails) {
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_key.pem"
  ocsp_staple_policy: lenient_stapling
  )EOF";

  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(tls_context_yaml), EnvoyException,
                            "OCSP response is required for must-staple certificate");
}

TEST_F(SslServerContextImplOcspTest, TestGetCertInformationWithOCSP) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto context = loadConfigYaml(yaml);
  auto cleanup = cleanUpHelper(context);

  const std::string valid_from = TEST_GOOD_OCSP_RESP_THIS_UPDATE;
  const std::string expiration = TEST_GOOD_OCSP_RESP_NEXT_UPDATE;

  std::string ocsp_json = absl::StrCat(R"EOF({
"valid_from": ")EOF",
                                       convertTimeCertInfoToCertDetails(valid_from), R"EOF(",
"expiration": ")EOF",
                                       convertTimeCertInfoToCertDetails(expiration), R"EOF("
}
)EOF");

  envoy::admin::v3::CertificateDetails::OcspDetails ocsp_details;
  TestUtility::loadFromJson(ocsp_json, ocsp_details);

  MessageDifferencer message_differencer;
  message_differencer.set_scope(MessageDifferencer::Scope::PARTIAL);
  EXPECT_TRUE(message_differencer.Compare(ocsp_details,
                                          context->getCertChainInformation()[0]->ocsp_details()));
}

class SslServerContextImplTicketTest : public SslContextImplTest {
public:
  void loadConfig(ServerContextConfigImpl& cfg) {
    Envoy::Ssl::ServerContextSharedPtr server_ctx(
        THROW_OR_RETURN_VALUE(manager_.createSslServerContext(*store_.rootScope(), cfg, nullptr),
                              Ssl::ServerContextSharedPtr));
    auto cleanup = cleanUpHelper(server_ctx);
  }

  void loadConfigV2(envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext& cfg) {
    // Must add a certificate for the config to be considered valid.
    envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
        cfg.mutable_common_tls_context()->add_tls_certificates();
    server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
        "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"));
    server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
        "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"));

    auto server_context_config =
        THROW_OR_RETURN_VALUE(ServerContextConfigImpl::create(cfg, factory_context_, {}, false),
                              std::unique_ptr<ServerContextConfigImpl>);
    loadConfig(*server_context_config);
  }

  void loadConfigYaml(const std::string& yaml) {
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
    auto cfg = THROW_OR_RETURN_VALUE(
        ServerContextConfigImpl::create(tls_context, factory_context_, {}, false),
        std::unique_ptr<ServerContextConfigImpl>);
    loadConfig(*cfg);
  }
};

// If no require_client_certificate is configured but a validation context IS configured, warn
// against using an insecure default.
TEST_F(SslContextImplTest, NoRequireClientCertWithValidationContext_InsecureDefault) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  EXPECT_CALL(factory_context_.server_context_.runtime_loader_.snapshot_,
              deprecatedFeatureEnabled(_, _))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(factory_context_.server_context_.runtime_loader_, countDeprecatedFeatureUse());
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_NO_THROW(loadConfig(*server_context_config));
}

TEST_F(SslServerContextImplTicketTest, TicketKeySuccess) {
  // Both keys are valid; no error should be thrown
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_b"
)EOF";
  loadConfigYaml(yaml);
}

TEST_F(SslServerContextImplTicketTest, TicketKeyInvalidLen) {
  // First key is valid, second key isn't. Should throw if any keys are invalid.
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_wrong_len"
)EOF";
  EXPECT_THROW(loadConfigYaml(yaml), EnvoyException);
}

TEST_F(SslServerContextImplTicketTest, TicketKeyInvalidCannotRead) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/this_file_does_not_exist"
)EOF";
  EXPECT_THROW(loadConfigYaml(yaml), std::exception);
}

TEST_F(SslServerContextImplTicketTest, TicketKeyNone) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext cfg;
  EXPECT_NO_THROW(loadConfigV2(cfg));
}

// A certificate selector can switch the handshake to a context without keys, which sends no
// ticket.
TEST_F(SslServerContextImplTicketTest, TicketKeyNoneSendsNoTicket) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  Envoy::Ssl::ServerContextSharedPtr server_context =
      *manager_.createSslServerContext(*store_.rootScope(), *server_context_config, nullptr);
  auto cleanup = cleanUpHelper(server_context);
  EXPECT_EQ(0, dynamic_cast<ServerContextImpl&>(*server_context)
                   .sessionTicketProcess(nullptr, nullptr, nullptr, nullptr, nullptr, 1));
}

TEST_F(SslServerContextImplTicketTest, TicketKeyInlineBytesSuccess) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext cfg;
  cfg.mutable_session_ticket_keys()->add_keys()->set_inline_bytes(std::string(80, '\0'));
  EXPECT_NO_THROW(loadConfigV2(cfg));
}

TEST_F(SslServerContextImplTicketTest, TicketKeyInlineStringSuccess) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext cfg;
  cfg.mutable_session_ticket_keys()->add_keys()->set_inline_string(std::string(80, '\0'));
  EXPECT_NO_THROW(loadConfigV2(cfg));
}

TEST_F(SslServerContextImplTicketTest, TicketKeyInlineBytesFailTooBig) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext cfg;
  cfg.mutable_session_ticket_keys()->add_keys()->set_inline_bytes(std::string(81, '\0'));
  EXPECT_THROW(loadConfigV2(cfg), EnvoyException);
}

TEST_F(SslServerContextImplTicketTest, TicketKeyInlineStringFailTooBig) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext cfg;
  cfg.mutable_session_ticket_keys()->add_keys()->set_inline_string(std::string(81, '\0'));
  EXPECT_THROW(loadConfigV2(cfg), EnvoyException);
}

TEST_F(SslServerContextImplTicketTest, TicketKeyInlineBytesFailTooSmall) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext cfg;
  cfg.mutable_session_ticket_keys()->add_keys()->set_inline_bytes(std::string(79, '\0'));
  EXPECT_THROW(loadConfigV2(cfg), EnvoyException);
}

TEST_F(SslServerContextImplTicketTest, TicketKeyInlineStringFailTooSmall) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext cfg;
  cfg.mutable_session_ticket_keys()->add_keys()->set_inline_string(std::string(79, '\0'));
  EXPECT_THROW(loadConfigV2(cfg), EnvoyException);
}

TEST_F(SslServerContextImplTicketTest, TicketKeySdsNotReady) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"));

  NiceMock<LocalInfo::MockLocalInfo> local_info;
  NiceMock<Event::MockDispatcher> dispatcher;
  NiceMock<Random::MockRandomGenerator> random;
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Init::MockManager> init_manager;
  EXPECT_CALL(factory_context_.server_context_, localInfo()).WillOnce(ReturnRef(local_info));
  EXPECT_CALL(factory_context_.server_context_, mainThreadDispatcher())
      .WillRepeatedly(ReturnRef(dispatcher));
  // EXPECT_CALL(factory_context_, random()).WillOnce(ReturnRef(random));
  EXPECT_CALL(factory_context_.server_context_, clusterManager())
      .WillOnce(ReturnRef(cluster_manager));
  EXPECT_CALL(factory_context_, initManager()).WillRepeatedly(ReturnRef(init_manager));
  auto* sds_secret_configs = tls_context.mutable_session_ticket_keys_sds_secret_config();
  sds_secret_configs->set_name("abc.com");
  sds_secret_configs->mutable_sds_config();
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  // When sds secret is not downloaded, config is not ready.
  EXPECT_FALSE(server_context_config->isReady());
  // Set various callbacks to config.
  NiceMock<Secret::MockSecretCallbacks> secret_callback;
  server_context_config->setSecretUpdateCallback(
      [&secret_callback]() { return secret_callback.onAddOrUpdateSecret(); });
  server_context_config->setSecretUpdateCallback([]() { return absl::OkStatus(); });
}

// Validate that client context config with static TLS ticket encryption keys is created
// successfully.
TEST_F(SslServerContextImplTicketTest, StaticTickeyKey) {
  envoy::extensions::transport_sockets::tls::v3::Secret secret_config;

  const std::string yaml = R"EOF(
name: "abc.com"
session_ticket_keys:
  keys:
    - filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
    - filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_b"
)EOF";

  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), secret_config);
  EXPECT_OK(factory_context_.server_context_.secretManager().addStaticSecret(secret_config));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"));

  tls_context.mutable_session_ticket_keys_sds_secret_config()->set_name("abc.com");

  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);

  EXPECT_TRUE(server_context_config->isReady());
  ASSERT_EQ(server_context_config->sessionTicketKeys().size(), 2);
}

TEST_F(SslServerContextImplTicketTest, CRLSuccess) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  EXPECT_NO_THROW(loadConfigYaml(yaml));
}

TEST_F(SslServerContextImplTicketTest, CRLInvalid) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/not_a_crl.crl"
)EOF";
  EXPECT_THROW_WITH_REGEX(loadConfigYaml(yaml), EnvoyException,
                          "^Failed to load CRL from .*/not_a_crl.crl$");
}

TEST_F(SslServerContextImplTicketTest, CRLWithNoCA) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/not_a_crl.crl"
)EOF";
  EXPECT_THROW_WITH_REGEX(loadConfigYaml(yaml), EnvoyException,
                          "^Failed to load CRL from .* without trusted CA$");
}

TEST_F(SslServerContextImplTicketTest, VerifySanWithNoCA) {
  const std::string yaml = R"EOF(
       common_tls_context:
          tls_certificates:
            certificate_chain:
              filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
            private_key:
              filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
          validation_context:
            match_typed_subject_alt_names:
            - san_type: URI
              matcher:
                exact: "spiffe://lyft.com/testclient"
)EOF";
  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(yaml), EnvoyException,
                            "SAN-based verification of peer certificates without trusted CA "
                            "is insecure and not allowed");
}

TEST_F(SslServerContextImplTicketTest, EmptyTrustedCA) {
  const std::string empty_ca_path = TestEnvironment::writeStringToFileForTest("test_envoy", "");
  const std::string yaml = fmt::format(R"EOF(
    common_tls_context:
      tls_certificates:
        certificate_chain:
          filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/san_dns_cert.pem"
        private_key:
          filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/san_dns_key.pem"
      validation_context:
        trusted_ca:
          filename: "{}"
  )EOF",
                                       empty_ca_path);
  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(yaml), EnvoyException,
                            fmt::format("file {} is empty", empty_ca_path));
}

TEST_F(SslServerContextImplTicketTest, EmptyTrustedCAInlineString) {
  const std::string yaml = R"EOF(
    common_tls_context:
      tls_certificates:
        certificate_chain:
          filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
        private_key:
          filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
      validation_context:
        trusted_ca:
          inline_string: ""
  )EOF";
  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(yaml), EnvoyException, "DataSource cannot be empty");
}

TEST_F(SslServerContextImplTicketTest, EmptyTrustedCAInlineBytes) {
  const std::string yaml = R"EOF(
    common_tls_context:
      tls_certificates:
        certificate_chain:
          filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
        private_key:
          filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
      validation_context:
        trusted_ca:
          inline_bytes: ""
  )EOF";
  EXPECT_THROW_WITH_MESSAGE(loadConfigYaml(yaml), EnvoyException, "DataSource cannot be empty");
}

TEST_F(SslServerContextImplTicketTest, ValidationContextWithPinnedCertificateHash) {
  std::string yaml = R"EOF(
    common_tls_context:
      tls_certificates:
        certificate_chain:
          filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
        private_key:
          filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
      validation_context:
        verify_certificate_hash: ")EOF";
  yaml += TEST_SAN_DNS_CERT_256_HASH;
  yaml += R"EOF("
  )EOF";
  EXPECT_NO_THROW(loadConfigYaml(yaml));
}

TEST_F(SslServerContextImplTicketTest, StatelessSessionResumptionEnabledByDefault) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);

  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_FALSE(server_context_config->disableStatelessSessionResumption());
}

TEST_F(SslServerContextImplTicketTest, StatelessSessionResumptionExplicitlyEnabled) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  disable_stateless_session_resumption: false
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);

  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_FALSE(server_context_config->disableStatelessSessionResumption());
}

TEST_F(SslServerContextImplTicketTest, StatelessSessionResumptionDisabled) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  disable_stateless_session_resumption: true
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);

  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_TRUE(server_context_config->disableStatelessSessionResumption());
}

TEST_F(SslServerContextImplTicketTest, StatelessSessionResumptionEnabledWhenKeyIsConfigured) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);

  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_FALSE(server_context_config->disableStatelessSessionResumption());
}

class ServerContextConfigImplTest : public SslCertsTest {
public:
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
};

// P-384 is in the default ECDH curves unless envoy.reloadable_features.p384_default_ecdh_curves
// is disabled, with and without the post-quantum default.
TEST_F(ServerContextConfigImplTest, DefaultCurvesIncludeP384) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_certificate_yaml = R"EOF(
  certificate_chain:
    filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
  private_key:
    filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_certificate_yaml),
                            *tls_context.mutable_common_tls_context()->add_tls_certificates());
  {
    auto server_context_config =
        *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    EXPECT_EQ(server_context_config->ecdhCurves(),
              FIPS_mode() ? "X25519MLKEM768:P-256:P-384" : "X25519MLKEM768:X25519:P-256:P-384");
  }
  {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues({{"envoy.reloadable_features.p384_default_ecdh_curves", "false"}});
    auto server_context_config =
        *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    EXPECT_EQ(server_context_config->ecdhCurves(),
              FIPS_mode() ? "X25519MLKEM768:P-256" : "X25519MLKEM768:X25519:P-256");
  }
  {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues({{"envoy.reloadable_features.pqc_default_ecdh_curves", "false"}});
    auto server_context_config =
        *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    EXPECT_EQ(server_context_config->ecdhCurves(),
              FIPS_mode() ? "P-256:P-384" : "X25519:P-256:P-384");
  }
  {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues({{"envoy.reloadable_features.pqc_default_ecdh_curves", "false"},
                                {"envoy.reloadable_features.p384_default_ecdh_curves", "false"}});
    auto server_context_config =
        *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    EXPECT_EQ(server_context_config->ecdhCurves(), FIPS_mode() ? "P-256" : "X25519:P-256");
  }
}

// Multiple TLS certificates are supported.
TEST_F(ServerContextConfigImplTest, MultipleTlsCertificates) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "No TLS certificates found for server context");
  const std::string rsa_tls_certificate_yaml = R"EOF(
  certificate_chain:
    filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
  private_key:
    filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
  )EOF";
  const std::string ecdsa_tls_certificate_yaml = R"EOF(
  certificate_chain:
    filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
  private_key:
    filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(rsa_tls_certificate_yaml),
                            *tls_context.mutable_common_tls_context()->add_tls_certificates());
  TestUtility::loadFromYaml(TestEnvironment::substitute(ecdsa_tls_certificate_yaml),
                            *tls_context.mutable_common_tls_context()->add_tls_certificates());
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  auto tls_certs = server_context_config->tlsCertificates();
  ASSERT_EQ(2, tls_certs.size());
  EXPECT_THAT(tls_certs[0].get().privateKeyPath(), EndsWith("selfsigned_key.pem"));
  EXPECT_THAT(tls_certs[1].get().privateKeyPath(), EndsWith("selfsigned_ecdsa_p256_key.pem"));
}

TEST_F(ServerContextConfigImplTest, TlsCertificatesAndSdsConfig) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "No TLS certificates found for server context");
  const std::string tls_certificate_yaml = R"EOF(
  certificate_chain:
    filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
  private_key:
    filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_certificate_yaml),
                            *tls_context.mutable_common_tls_context()->add_tls_certificates());
  tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs();
  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "SDS and non-SDS TLS certificates may not be mixed in server contexts");
}

// max_send_fragment is read from CommonTlsContext, is unset by default, and the configured value
// builds a working server context.
TEST_F(ServerContextConfigImplTest, MaxSendFragment) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
  )EOF";
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  EXPECT_EQ(std::nullopt,
            (*ServerContextConfigImpl::create(tls_context, factory_context_, {}, false))
                ->maxSendFragment());

  tls_context.mutable_common_tls_context()->mutable_max_send_fragment()->set_value(8192);
  TestUtility::validate(tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_EQ(8192, server_context_config->maxSendFragment());

  ContextManagerImpl manager(factory_context_.server_context_);
  Envoy::Ssl::ServerContextSharedPtr server_context =
      *manager.createSslServerContext(*store_.rootScope(), *server_context_config, nullptr);
  EXPECT_NE(nullptr, server_context);
  manager.removeContext(server_context);
}

// max_send_fragment must be within the TLS record plaintext limits that BoringSSL accepts.
TEST_F(ServerContextConfigImplTest, MaxSendFragmentOutOfRange) {
  for (const uint32_t max_send_fragment : {0u, 511u, 16385u}) {
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    tls_context.mutable_common_tls_context()->mutable_max_send_fragment()->set_value(
        max_send_fragment);
    EXPECT_THROW_WITH_REGEX(TestUtility::validate(tls_context), EnvoyException, "MaxSendFragment");
  }
}

TEST_F(ServerContextConfigImplTest, SdsConfigNoName) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs();
  EXPECT_THROW_WITH_REGEX(
      TestUtility::validate<envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext>(
          tls_context),
      EnvoyException, "Proto constraint validation failed");
}

TEST_F(ServerContextConfigImplTest, MultiSdsConfig) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs()->set_name(
      "server_cert1");
  tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs()->set_name(
      "server_cert2");
  tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs()->set_name(
      "server_cert3");
  EXPECT_NO_THROW(
      TestUtility::validate<envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext>(
          tls_context));
}

TEST_F(ServerContextConfigImplTest, SecretNotReady) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  NiceMock<Init::MockManager> init_manager;
  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(factory_context_.server_context_, localInfo()).WillOnce(ReturnRef(local_info));
  EXPECT_CALL(factory_context_, initManager()).WillRepeatedly(ReturnRef(init_manager));
  EXPECT_CALL(factory_context_.server_context_, mainThreadDispatcher())
      .WillRepeatedly(ReturnRef(dispatcher));
  auto sds_secret_configs =
      tls_context.mutable_common_tls_context()->mutable_tls_certificate_sds_secret_configs()->Add();
  sds_secret_configs->set_name("abc.com");
  sds_secret_configs->mutable_sds_config();
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  // When sds secret is not downloaded, config is not ready.
  EXPECT_FALSE(server_context_config->isReady());
  // Set various callbacks to config.
  NiceMock<Secret::MockSecretCallbacks> secret_callback;
  server_context_config->setSecretUpdateCallback(
      [&secret_callback]() { return secret_callback.onAddOrUpdateSecret(); });
  server_context_config->setSecretUpdateCallback([]() { return absl::OkStatus(); });
}

// Validate server context config supports SDS, and is marked as not ready if dynamic
// certificate validation context is not yet downloaded.
TEST_F(ServerContextConfigImplTest, ValidationContextNotReady) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"));
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  NiceMock<Init::MockManager> init_manager;
  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(factory_context_.server_context_, localInfo()).WillOnce(ReturnRef(local_info));
  EXPECT_CALL(factory_context_, initManager()).WillRepeatedly(ReturnRef(init_manager));
  EXPECT_CALL(factory_context_.server_context_, mainThreadDispatcher())
      .WillRepeatedly(ReturnRef(dispatcher));
  auto sds_secret_configs =
      tls_context.mutable_common_tls_context()->mutable_validation_context_sds_secret_config();
  sds_secret_configs->set_name("abc.com");
  sds_secret_configs->mutable_sds_config();
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  // When sds secret is not downloaded, config is not ready.
  EXPECT_FALSE(server_context_config->isReady());
  // Set various callbacks to config.
  NiceMock<Secret::MockSecretCallbacks> secret_callback;
  server_context_config->setSecretUpdateCallback(
      [&secret_callback]() { return secret_callback.onAddOrUpdateSecret(); });
  server_context_config->setSecretUpdateCallback([]() { return absl::OkStatus(); });
}

// TlsCertificate messages must have a cert for servers.
TEST_F(ServerContextConfigImplTest, TlsCertificateNonEmpty) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  tls_context.mutable_common_tls_context()->add_tls_certificates();
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  ContextManagerImpl manager(factory_context_.server_context_);
  EXPECT_EQ(manager.createSslServerContext(*store_.rootScope(), *server_context_config, nullptr)
                .status()
                .message(),
            "Server TlsCertificates must have a certificate specified");
}

// Cannot ignore certificate expiration without a trusted CA.
TEST_F(ServerContextConfigImplTest, InvalidIgnoreCertsNoCA) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();

  server_validation_ctx->set_allow_expired_certificate(true);

  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "Certificate validity period is always ignored without trusted CA");

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"));

  server_validation_ctx->set_allow_expired_certificate(false);

  EXPECT_NO_THROW(auto server_context_config =
                      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false));

  server_validation_ctx->set_allow_expired_certificate(true);

  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "Certificate validity period is always ignored without trusted CA");

  // But once you add a trusted CA, you should be able to create the context.
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));

  EXPECT_NO_THROW(auto server_context_config =
                      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false));
}

TEST_F(ServerContextConfigImplTest, PrivateKeyMethodLoadFailureNoProvider) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  NiceMock<Ssl::MockContextManager> context_manager;
  NiceMock<Ssl::MockPrivateKeyMethodManager> private_key_method_manager;
  EXPECT_CALL(factory_context_.server_context_, sslContextManager())
      .WillOnce(ReturnRef(context_manager));
  EXPECT_CALL(context_manager, privateKeyMethodManager())
      .WillOnce(ReturnRef(private_key_method_manager));
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key_provider:
        provider_name: mock_provider
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            test_value: 100
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "Failed to load private key provider: mock_provider");
}

TEST_F(ServerContextConfigImplTest, PrivateKeyMethodLoadFailureNoProviderFallback) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  NiceMock<Ssl::MockContextManager> context_manager;
  NiceMock<Ssl::MockPrivateKeyMethodManager> private_key_method_manager;
  EXPECT_CALL(factory_context_.server_context_, sslContextManager())
      .WillOnce(ReturnRef(context_manager));
  EXPECT_CALL(context_manager, privateKeyMethodManager())
      .WillOnce(ReturnRef(private_key_method_manager));
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key_provider:
        provider_name: mock_provider
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            test_value: 100
        fallback: true
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "Failed to load private key provider: mock_provider");
}

TEST_F(ServerContextConfigImplTest, PrivateKeyMethodLoadFailureNoMethod) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  tls_context.mutable_common_tls_context()->add_tls_certificates();
  NiceMock<Ssl::MockContextManager> context_manager;
  NiceMock<Ssl::MockPrivateKeyMethodManager> private_key_method_manager;
  auto private_key_method_provider_ptr =
      std::make_shared<NiceMock<Ssl::MockPrivateKeyMethodProvider>>();
  ContextManagerImpl manager(factory_context_.server_context_);
  EXPECT_CALL(factory_context_.server_context_, sslContextManager())
      .WillOnce(ReturnRef(context_manager));
  EXPECT_CALL(context_manager, privateKeyMethodManager())
      .WillOnce(ReturnRef(private_key_method_manager));
  EXPECT_CALL(private_key_method_manager, createPrivateKeyMethodProvider(_, _))
      .WillOnce(Return(private_key_method_provider_ptr));
  EXPECT_CALL(*private_key_method_provider_ptr, isAvailable()).WillRepeatedly(Return(true));
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key_provider:
        provider_name: mock_provider
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            test_value: 100
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_EQ(manager.createSslServerContext(*store_.rootScope(), *server_context_config, nullptr)
                .status()
                .message(),
            "Failed to get BoringSSL private key method from provider");
}

TEST_F(ServerContextConfigImplTest, PrivateKeyMethodLoadSuccess) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  NiceMock<Ssl::MockContextManager> context_manager;
  NiceMock<Ssl::MockPrivateKeyMethodManager> private_key_method_manager;
  auto private_key_method_provider_ptr =
      std::make_shared<NiceMock<Ssl::MockPrivateKeyMethodProvider>>();
  EXPECT_CALL(factory_context_.server_context_, sslContextManager())
      .WillOnce(ReturnRef(context_manager));
  EXPECT_CALL(context_manager, privateKeyMethodManager())
      .WillOnce(ReturnRef(private_key_method_manager));
  EXPECT_CALL(private_key_method_manager, createPrivateKeyMethodProvider(_, _))
      .WillOnce(Return(private_key_method_provider_ptr));
  EXPECT_CALL(*private_key_method_provider_ptr, isAvailable()).WillRepeatedly(Return(true));
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key_provider:
        provider_name: mock_provider
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            test_value: 100
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
}

TEST_F(ServerContextConfigImplTest, PrivateKeyMethodFallback) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  NiceMock<Ssl::MockContextManager> context_manager;
  NiceMock<Ssl::MockPrivateKeyMethodManager> private_key_method_manager;
  auto private_key_method_provider_ptr =
      std::make_shared<NiceMock<Ssl::MockPrivateKeyMethodProvider>>();
  EXPECT_CALL(factory_context_.server_context_, sslContextManager())
      .WillOnce(ReturnRef(context_manager));
  EXPECT_CALL(context_manager, privateKeyMethodManager())
      .WillOnce(ReturnRef(private_key_method_manager));
  EXPECT_CALL(private_key_method_manager, createPrivateKeyMethodProvider(_, _))
      .WillOnce(Return(private_key_method_provider_ptr));
  EXPECT_CALL(*private_key_method_provider_ptr, isAvailable()).WillRepeatedly(Return(false));
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
      private_key_provider:
        provider_name: mock_provider
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            test_value: 100
        fallback: true
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
}

// Test that if both typed and untyped matchers for sans are specified, we
// ignore the untyped matchers.
TEST_F(ServerContextConfigImplTest, DeprecatedSanMatcher) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  NiceMock<Ssl::MockContextManager> context_manager;
  NiceMock<Ssl::MockPrivateKeyMethodManager> private_key_method_manager;
  auto private_key_method_provider_ptr =
      std::make_shared<NiceMock<Ssl::MockPrivateKeyMethodProvider>>();
  const std::string yaml =
      R"EOF(
      common_tls_context:
        tls_certificates:
        - certificate_chain:
            filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
          private_key:
            filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
        validation_context:
          trusted_ca: { filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem" }
          allow_expired_certificate: true
          match_typed_subject_alt_names:
          - san_type: DNS
            matcher:
              exact: "foo1.example"
          match_subject_alt_names:
            exact: "foo2.example"
      )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);

  std::unique_ptr<ServerContextConfigImpl> server_context_config;
  EXPECT_LOG_CONTAINS("warning",
                      "Ignoring match_subject_alt_names as match_typed_subject_alt_names is also "
                      "specified, and the former is deprecated.",
                      server_context_config = *ServerContextConfigImpl::create(
                          tls_context, factory_context_, {}, false));
  EXPECT_EQ(server_context_config->certificateValidationContext()->subjectAltNameMatchers().size(),
            1);
  EXPECT_EQ(
      server_context_config->certificateValidationContext()->subjectAltNameMatchers()[0].san_type(),
      envoy::extensions::transport_sockets::tls::v3::SubjectAltNameMatcher::DNS);
  EXPECT_EQ(server_context_config->certificateValidationContext()
                ->subjectAltNameMatchers()[0]
                .matcher()
                .exact(),
            "foo1.example");
}

TEST_F(ServerContextConfigImplTest, Pkcs12LoadFailureBothPkcs12AndMethod) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  NiceMock<Ssl::MockContextManager> context_manager;
  NiceMock<Ssl::MockPrivateKeyMethodManager> private_key_method_manager;
  auto private_key_method_provider_ptr =
      std::make_shared<NiceMock<Ssl::MockPrivateKeyMethodProvider>>();
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - pkcs12:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_certkeychain.p12"
      private_key_provider:
        provider_name: mock_provider
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            test_value: 100
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "Certificate configuration can't have both pkcs12 and private_key_provider");
}

TEST_F(ServerContextConfigImplTest, Pkcs12LoadFailureBothPkcs12AndKey) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - pkcs12:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_certkeychain.p12"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "Certificate configuration can't have both pkcs12 and private_key");
}

TEST_F(ServerContextConfigImplTest, Pkcs12LoadFailureBothPkcs12AndCertChain) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const std::string tls_context_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      pkcs12:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_certkeychain.p12"
  )EOF";
  TestUtility::loadFromYaml(TestEnvironment::substitute(tls_context_yaml), tls_context);
  EXPECT_EQ(
      ServerContextConfigImpl::create(tls_context, factory_context_, {}, false).status().message(),
      "Certificate configuration can't have both pkcs12 and certificate_chain");
}

// TODO: test throw from additional_init

// Subclass ContextImpl so we can instantiate directly from tests, despite the
// constructor being protected.
class TestContextImpl : public ContextImpl {
public:
  TestContextImpl(Stats::Scope& scope, const Envoy::Ssl::ContextConfig& config,
                  Server::Configuration::ServerFactoryContext& factory_context,
                  absl::Status& creation_status)
      : ContextImpl(scope, config, config.tlsCertificates(), factory_context, nullptr,
                    creation_status),
        pool_(scope.symbolTable()), fallback_(pool_.add("fallback")) {}

  void incCounter(absl::string_view name, absl::string_view value) {
    ContextImpl::incCounter(pool_.add(name), pool_.add("test.tag"), value, fallback_);
  }

  Stats::StatNamePool pool_;
  const Stats::StatName fallback_;
};

class SslContextStatsTest : public SslContextImplTest {
protected:
  SslContextStatsTest() {
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context_);
    client_context_config_ = *ClientContextConfigImpl::create(tls_context_, factory_context_);
    absl::Status creation_status = absl::OkStatus();
    context_ = std::make_unique<TestContextImpl>(*store_.rootScope(), *client_context_config_,
                                                 server_factory_context_, creation_status);
    EXPECT_OK(creation_status);
  }

  Stats::TestUtil::TestStore store_;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context_;
  std::unique_ptr<ClientContextConfigImpl> client_context_config_;
  std::unique_ptr<TestContextImpl> context_;
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  )EOF";
};

TEST_F(SslContextStatsTest, IncOnlyKnownCounters) {
  // Incrementing a value for a cipher that is part of the configuration works, and
  // we'll be able to find the value in the stats store.
  for (const auto& cipher :
       {"TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384", "TLS_CHACHA20_POLY1305_SHA256"}) {
    // Test supported built-in TLS v1.3 cipher suites
    // https://tools.ietf.org/html/rfc8446#appendix-B.4.
    context_->incCounter("ssl.ciphers", cipher);
    Stats::CounterOptConstRef stat =
        store_.findCounterByString(absl::StrCat("ssl.ciphers.", cipher));
    ASSERT_TRUE(stat.has_value());
    EXPECT_EQ(1, stat->value());
    // The value is an explicit tag of the stat and leaves the tag-extracted name.
    EXPECT_EQ("ssl.ciphers", stat->tagExtractedName());
    ASSERT_EQ(1U, stat->tags().size());
    EXPECT_EQ("test.tag", stat->tags()[0].name_);
    EXPECT_EQ(cipher, stat->tags()[0].value_);
  }

  // Incrementing a stat for a random unknown cipher does not work. A
  // rate-limited error log message will also be generated but that is hard to
  // test as it is dependent on timing and test-ordering.
  EXPECT_DEBUG_DEATH(context_->incCounter("ssl.ciphers", "unexpected"),
                     "Unexpected ssl.ciphers value: unexpected");
  EXPECT_FALSE(store_.findCounterByString("ssl.ciphers.unexpected"));

  // We will account for the 'unexpected' cipher as "fallback", however in debug
  // mode that will not work as the ENVOY_BUG macro will assert first, thus the
  // fallback registration does not occur. So we test for the fallback only in
  // release builds.
#ifdef NDEBUG
  Stats::CounterOptConstRef stat = store_.findCounterByString("ssl.ciphers.fallback");
  ASSERT_TRUE(stat.has_value());
  EXPECT_EQ(1, stat->value());
#endif
}

class CertificateNamingTest : public SslCertsTest {
protected:
  // The hash part of a name generated for a certificate without an SDS name.
  static std::string nameHash(absl::string_view data) {
    return Hex::encode(Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(data))
        .substr(0, 8);
  }

  // Returns the names of the certificates of a context with one certificate chain per data source.
  std::vector<std::string>
  certificateNames(const std::vector<envoy::config::core::v3::DataSource>& chains) {
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    for (const auto& chain : chains) {
      auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
      *tls_cert->mutable_certificate_chain() = chain;
      tls_cert->mutable_private_key()->set_inline_string("dummy_key");
    }
    auto server_context_config =
        *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    std::vector<std::string> names;
    for (const auto& tls_cert : server_context_config->tlsCertificates()) {
      names.push_back(tls_cert.get().certificateName());
    }
    return names;
  }

  static envoy::config::core::v3::DataSource fileSource(const std::string& path) {
    envoy::config::core::v3::DataSource source;
    source.set_filename(path);
    return source;
  }

  const std::string rsa_cert_path_{TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem")};
  const std::string ecdsa_cert_path_{TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem")};
};

TEST_F(CertificateNamingTest, TlsCertificateInlineNaming) {
  std::string cert_data = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"));

  // Setup CommonTlsContext with inline certificate
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  tls_cert->mutable_certificate_chain()->set_inline_bytes(cert_data);
  tls_cert->mutable_private_key()->set_inline_string("dummy_key");

  // Calculate expected hash
  Buffer::OwnedImpl buffer(cert_data);
  std::string expected_hash =
      Hex::encode(Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(buffer))
          .substr(0, 8);

  // Create and check the context config
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);

  auto tls_certs = server_context_config->tlsCertificates();
  ASSERT_EQ(1, tls_certs.size());
  EXPECT_EQ("unnamed_cert_" + expected_hash, tls_certs[0].get().certificateName());
}

// Certificates loaded from files are named after the hash of the loaded chain, like `inline_bytes`
// ones, so that the certificates of a context get distinct names.
TEST_F(CertificateNamingTest, TlsCertificateFileNaming) {
  EXPECT_EQ(
      std::vector<std::string>(
          {"unnamed_cert_" + nameHash(TestEnvironment::readFileToStringForTest(rsa_cert_path_)),
           "unnamed_cert_" + nameHash(TestEnvironment::readFileToStringForTest(ecdsa_cert_path_))}),
      certificateNames({fileSource(rsa_cert_path_), fileSource(ecdsa_cert_path_)}));
}

TEST_F(CertificateNamingTest, TlsCertificateFileNamingLegacy) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_distinct_unnamed_certificate_names", "false"}});
  // Only `inline_bytes` contributes to the legacy name, so the certificates share a name.
  EXPECT_EQ(
      std::vector<std::string>({"unnamed_cert_" + nameHash(""), "unnamed_cert_" + nameHash("")}),
      certificateNames({fileSource(rsa_cert_path_), fileSource(ecdsa_cert_path_)}));
}

TEST_F(CertificateNamingTest, TlsCertificateInlineStringNaming) {
  const std::string cert_data = TestEnvironment::readFileToStringForTest(rsa_cert_path_);
  envoy::config::core::v3::DataSource source;
  source.set_inline_string(cert_data);
  EXPECT_EQ(std::vector<std::string>({"unnamed_cert_" + nameHash(cert_data)}),
            certificateNames({source}));
}

TEST_F(CertificateNamingTest, TlsCertificateEnvironmentVariableNaming) {
  const std::string variable = "ENVOY_TEST_TLS_CERTIFICATE_NAMING";
  const std::string cert_data = TestEnvironment::readFileToStringForTest(rsa_cert_path_);
  TestEnvironment::setEnvVar(variable, cert_data, 1);
  envoy::config::core::v3::DataSource source;
  source.set_environment_variable(variable);
  EXPECT_EQ(std::vector<std::string>({"unnamed_cert_" + nameHash(cert_data)}),
            certificateNames({source}));
  TestEnvironment::unsetEnvVar(variable);
}

TEST_F(CertificateNamingTest, TlsCertificatePkcs12Naming) {
  const std::string path = TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns3_certkeychain.p12");
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  tls_context.mutable_common_tls_context()->add_tls_certificates()->mutable_pkcs12()->set_filename(
      path);
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);

  auto tls_certs = server_context_config->tlsCertificates();
  ASSERT_EQ(1, tls_certs.size());
  EXPECT_EQ("unnamed_cert_" + nameHash(TestEnvironment::readFileToStringForTest(path)),
            tls_certs[0].get().certificateName());
}

TEST_F(CertificateNamingTest, CACertificateInlineNaming) {
  std::string ca_cert_data = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  std::string tls_cert_data = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"));
  std::string key_data = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"));

  // Setup context with both TLS cert and CA cert
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  // Add TLS certificate first (required for server context)
  auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  tls_cert->mutable_certificate_chain()->set_inline_bytes(tls_cert_data);
  tls_cert->mutable_private_key()->set_inline_bytes(key_data);

  tls_context.mutable_common_tls_context()
      ->mutable_validation_context()
      ->mutable_trusted_ca()
      ->set_inline_bytes(ca_cert_data);

  // Calculate expected hash
  Buffer::OwnedImpl buffer(ca_cert_data);
  std::string expected_hash =
      Hex::encode(Envoy::Common::Crypto::UtilitySingleton::get().getSha256Digest(buffer))
          .substr(0, 8);

  // Create the context config
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);

  // Verify the CA cert name
  ASSERT_NE(nullptr, server_context_config->certificateValidationContext());
  EXPECT_EQ("unnamed_ca_cert_" + expected_hash,
            server_context_config->certificateValidationContext()->caCertName());
}

// A name configured in a TlsCertificate is used instead of a generated one, and certificates may
// share a name.
TEST_F(CertificateNamingTest, TlsCertificateConfiguredName) {
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  for (const auto& [path, name] : std::vector<std::pair<std::string, std::string>>{
           {rsa_cert_path_, "rsa"}, {ecdsa_cert_path_, "shared"}, {rsa_cert_path_, "shared"}}) {
    auto* tls_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
    tls_cert->set_name(name);
    *tls_cert->mutable_certificate_chain() = fileSource(path);
    tls_cert->mutable_private_key()->set_inline_string("dummy_key");
  }
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);

  auto tls_certs = server_context_config->tlsCertificates();
  ASSERT_EQ(3, tls_certs.size());
  EXPECT_EQ("rsa", tls_certs[0].get().certificateName());
  EXPECT_EQ("shared", tls_certs[1].get().certificateName());
  EXPECT_EQ("shared", tls_certs[2].get().certificateName());
}

// A name configured in a TlsCertificate takes precedence over the name of the SDS secret that
// delivers it.
TEST_F(CertificateNamingTest, TlsCertificateConfiguredNameOverridesSdsSecretName) {
  for (const auto& [secret_name, name] : std::vector<std::pair<std::string, std::string>>{
           {"named_secret", "rsa"}, {"unnamed_secret", ""}}) {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(secret_name);
    auto* tls_cert = secret.mutable_tls_certificate();
    tls_cert->set_name(name);
    *tls_cert->mutable_certificate_chain() = fileSource(rsa_cert_path_);
    tls_cert->mutable_private_key()->set_inline_string("dummy_key");
    EXPECT_OK(factory_context_.server_context_.secretManager().addStaticSecret(secret));
  }

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs()->set_name(
      "named_secret");
  tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs()->set_name(
      "unnamed_secret");
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);

  auto tls_certs = server_context_config->tlsCertificates();
  ASSERT_EQ(2, tls_certs.size());
  EXPECT_EQ("rsa", tls_certs[0].get().certificateName());
  EXPECT_EQ("unnamed_secret", tls_certs[1].get().certificateName());
}

class CertificateValidationContextNamingTest : public CertificateNamingTest {
protected:
  // Returns the name of the CA certificates of a server context with the given common config, to
  // which a TLS certificate is added.
  std::string caCertName(envoy::extensions::transport_sockets::tls::v3::CommonTlsContext common) {
    auto* tls_cert = common.add_tls_certificates();
    *tls_cert->mutable_certificate_chain() = fileSource(rsa_cert_path_);
    tls_cert->mutable_private_key()->set_inline_string("dummy_key");
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    *tls_context.mutable_common_tls_context() = std::move(common);
    auto server_context_config =
        *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
    EXPECT_NE(nullptr, server_context_config->certificateValidationContext());
    return server_context_config->certificateValidationContext()->caCertName();
  }

  // Adds a static SDS secret with a validation context of the given name.
  void addValidationContextSecret(const std::string& secret_name, const std::string& name) {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(secret_name);
    secret.mutable_validation_context()->set_name(name);
    *secret.mutable_validation_context()->mutable_trusted_ca() = fileSource(ca_cert_path_);
    EXPECT_OK(factory_context_.server_context_.secretManager().addStaticSecret(secret));
  }

  const std::string ca_cert_path_{
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem")};
  const std::string intermediate_ca_cert_path_{TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/intermediate_ca_cert.pem")};
};

// CA certificates loaded from a file are named after the hash of the loaded data, like
// `inline_bytes` ones, so that the validation contexts of a listener or cluster get distinct names.
TEST_F(CertificateValidationContextNamingTest, TrustedCaFileNaming) {
  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext common;
  *common.mutable_validation_context()->mutable_trusted_ca() = fileSource(ca_cert_path_);
  EXPECT_EQ("unnamed_ca_cert_" + nameHash(TestEnvironment::readFileToStringForTest(ca_cert_path_)),
            caCertName(common));
  *common.mutable_validation_context()->mutable_trusted_ca() =
      fileSource(intermediate_ca_cert_path_);
  EXPECT_EQ("unnamed_ca_cert_" +
                nameHash(TestEnvironment::readFileToStringForTest(intermediate_ca_cert_path_)),
            caCertName(common));
}

TEST_F(CertificateValidationContextNamingTest, TrustedCaFileNamingLegacy) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_distinct_unnamed_certificate_names", "false"}});
  // Only `inline_bytes` contributes to the legacy name, so all CA files share a name.
  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext common;
  *common.mutable_validation_context()->mutable_trusted_ca() = fileSource(ca_cert_path_);
  EXPECT_EQ("unnamed_ca_cert_" + nameHash(""), caCertName(common));
}

TEST_F(CertificateValidationContextNamingTest, TrustedCaInlineStringNaming) {
  const std::string ca_cert_data = TestEnvironment::readFileToStringForTest(ca_cert_path_);
  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext common;
  common.mutable_validation_context()->mutable_trusted_ca()->set_inline_string(ca_cert_data);
  EXPECT_EQ("unnamed_ca_cert_" + nameHash(ca_cert_data), caCertName(common));
}

// Without trusted_ca, there is no data to hash.
TEST_F(CertificateValidationContextNamingTest, NoTrustedCaNaming) {
  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext common;
  common.mutable_validation_context();
  EXPECT_EQ("unnamed_ca_cert", caCertName(common));
}

TEST_F(CertificateValidationContextNamingTest, ConfiguredNameInline) {
  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext common;
  common.mutable_validation_context()->set_name("my_ca");
  *common.mutable_validation_context()->mutable_trusted_ca() = fileSource(ca_cert_path_);
  EXPECT_EQ("my_ca", caCertName(common));
}

// A name configured in a validation context takes precedence over the name of the SDS secret that
// delivers it.
TEST_F(CertificateValidationContextNamingTest, ConfiguredNameOverridesSdsSecretName) {
  addValidationContextSecret("named_secret", "my_ca");
  addValidationContextSecret("unnamed_secret", "");

  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext common;
  common.mutable_validation_context_sds_secret_config()->set_name("named_secret");
  EXPECT_EQ("my_ca", caCertName(common));
  common.mutable_validation_context_sds_secret_config()->set_name("unnamed_secret");
  EXPECT_EQ("unnamed_secret", caCertName(common));
}

// In a combined validation context, a name configured in the validation context delivered by SDS
// takes precedence over one configured in the default validation context, which takes precedence
// over the name of the SDS secret.
TEST_F(CertificateValidationContextNamingTest, ConfiguredNameInCombinedValidationContext) {
  addValidationContextSecret("named_secret", "sds_ca");
  addValidationContextSecret("unnamed_secret", "");

  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext common;
  auto* combined = common.mutable_combined_validation_context();
  combined->mutable_default_validation_context()->set_name("default_ca");
  combined->mutable_validation_context_sds_secret_config()->set_name("named_secret");
  EXPECT_EQ("sds_ca", caCertName(common));
  combined->mutable_validation_context_sds_secret_config()->set_name("unnamed_secret");
  EXPECT_EQ("default_ca", caCertName(common));
  combined->mutable_default_validation_context()->clear_name();
  EXPECT_EQ("unnamed_secret", caCertName(common));
}

class CertificateExpirationMetricsTest : public SslCertsTest {
public:
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
};

TEST_F(CertificateExpirationMetricsTest, ServerCertificateExpirationMetrics) {
  const std::string yaml = R"EOF(
common_tls_context:
  tls_certificates:
    certificate_chain:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
    private_key:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);

  Stats::TestUtil::TestStore store;
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);

  auto tls_certs = server_context_config->tlsCertificates();
  ASSERT_EQ(1, tls_certs.size());
  std::string actual_cert_name = tls_certs[0].get().certificateName();

  absl::Status creation_status = absl::OkStatus();
  TestContextImpl context(*store.rootScope(), *server_context_config, server_factory_context_,
                          creation_status);
  ASSERT_OK(creation_status);

  std::string expected_metric_name =
      absl::StrCat("ssl.certificate.", actual_cert_name, ".expiration_unix_time_seconds");

  auto cert_expiry =
      TestUtility::parseTime(TEST_SELFSIGNED_CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT");
  uint64_t expected_expiry = absl::ToUnixSeconds(cert_expiry);

  auto gauge_opt = store.findGaugeByString(expected_metric_name);
  ASSERT_TRUE(gauge_opt.has_value());
  EXPECT_EQ(gauge_opt->value(), expected_expiry);

  // The certificate name is an explicit tag of the gauge and leaves the tag-extracted name.
  EXPECT_EQ("ssl.certificate.expiration_unix_time_seconds", gauge_opt->tagExtractedName());
  ASSERT_EQ(1U, gauge_opt->tags().size());
  EXPECT_EQ("envoy.tls_certificate", gauge_opt->tags()[0].name_);
  EXPECT_EQ(actual_cert_name, gauge_opt->tags()[0].value_);
}

// Each certificate of a context that is loaded from a file has its own expiration gauge.
TEST_F(CertificateExpirationMetricsTest, MultipleFileCertificatesExpirationMetrics) {
  const std::string yaml = R"EOF(
common_tls_context:
  tls_certificates:
  - certificate_chain:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
    private_key:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
  - certificate_chain:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
    private_key:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);

  Stats::TestUtil::TestStore store;
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);

  auto tls_certs = server_context_config->tlsCertificates();
  ASSERT_EQ(2, tls_certs.size());
  const std::string rsa_cert_name = tls_certs[0].get().certificateName();
  const std::string ecdsa_cert_name = tls_certs[1].get().certificateName();
  EXPECT_NE(rsa_cert_name, ecdsa_cert_name);

  absl::Status creation_status = absl::OkStatus();
  TestContextImpl context(*store.rootScope(), *server_context_config, server_factory_context_,
                          creation_status);
  ASSERT_OK(creation_status);

  auto rsa_gauge = store.findGaugeByString(
      absl::StrCat("ssl.certificate.", rsa_cert_name, ".expiration_unix_time_seconds"));
  ASSERT_TRUE(rsa_gauge.has_value());
  EXPECT_EQ(absl::ToUnixSeconds(
                TestUtility::parseTime(TEST_SELFSIGNED_CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT")),
            rsa_gauge->value());

  auto ecdsa_gauge = store.findGaugeByString(
      absl::StrCat("ssl.certificate.", ecdsa_cert_name, ".expiration_unix_time_seconds"));
  ASSERT_TRUE(ecdsa_gauge.has_value());
  EXPECT_GT(ecdsa_gauge->value(), 0);
}

// The configured name of a certificate keys its expiration gauge.
TEST_F(CertificateExpirationMetricsTest, ConfiguredNameExpirationMetrics) {
  const std::string yaml = R"EOF(
common_tls_context:
  tls_certificates:
  - name: rsa
    certificate_chain:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
    private_key:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);

  Stats::TestUtil::TestStore store;
  auto server_context_config =
      *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  absl::Status creation_status = absl::OkStatus();
  TestContextImpl context(*store.rootScope(), *server_context_config, server_factory_context_,
                          creation_status);
  ASSERT_OK(creation_status);

  auto gauge = store.findGaugeByString("ssl.certificate.rsa.expiration_unix_time_seconds");
  ASSERT_TRUE(gauge.has_value());
  EXPECT_EQ(absl::ToUnixSeconds(
                TestUtility::parseTime(TEST_SELFSIGNED_CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT")),
            gauge->value());
}

TEST_F(CertificateExpirationMetricsTest, ClientCertificateExpirationMetrics) {
  const std::string yaml = R"EOF(
common_tls_context:
  tls_certificates:
    certificate_chain:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
    private_key:
      filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);

  Stats::TestUtil::TestStore store;
  auto client_context_config = *ClientContextConfigImpl::create(tls_context, factory_context_);

  auto tls_certs = client_context_config->tlsCertificates();
  ASSERT_EQ(1, tls_certs.size());
  std::string actual_cert_name = tls_certs[0].get().certificateName();

  absl::Status creation_status = absl::OkStatus();
  TestContextImpl context(*store.rootScope(), *client_context_config, server_factory_context_,
                          creation_status);
  ASSERT_OK(creation_status);

  std::string expected_metric_name =
      absl::StrCat("ssl.certificate.", actual_cert_name, ".expiration_unix_time_seconds");

  auto cert_expiry =
      TestUtility::parseTime(TEST_SELFSIGNED_CERT_NOT_AFTER, "%b %d %H:%M:%S %Y GMT");
  uint64_t expected_expiry = absl::ToUnixSeconds(cert_expiry);

  auto gauge_opt = store.findGaugeByString(expected_metric_name);
  ASSERT_TRUE(gauge_opt.has_value());
  EXPECT_EQ(gauge_opt->value(), expected_expiry);

  // The certificate name is an explicit tag of the gauge and leaves the tag-extracted name.
  EXPECT_EQ("ssl.certificate.expiration_unix_time_seconds", gauge_opt->tagExtractedName());
  ASSERT_EQ(1U, gauge_opt->tags().size());
  EXPECT_EQ("envoy.tls_certificate", gauge_opt->tags()[0].name_);
  EXPECT_EQ(actual_cert_name, gauge_opt->tags()[0].value_);
}

// The per-certificate stats of a TLS context are in a scope that is released with the context. The
// tests use a ThreadLocalStoreImpl, which frees the stats that no scope holds, unlike the isolated
// stores of the other tests. The parameter enables the explicit tags of the store.
class CertificateStatsLifetimeTest : public SslContextImplTest,
                                     public testing::WithParamInterface<bool> {
protected:
  CertificateStatsLifetimeTest() {
    thread_local_store_.setUseExplicitTags(GetParam());
    const std::string yaml = R"EOF(
common_tls_context:
  tls_certificates:
    certificate_chain:
      filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
    private_key:
      filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  validation_context:
    trusted_ca:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
    config_ = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  }

  // A scope like the one of a listener, which outlives the TLS contexts of its filter chains.
  Stats::ScopeSharedPtr createListenerScope() {
    const std::vector<Stats::TagStringView> tags{{"envoy.listener_address", "test"}};
    return thread_local_store_.createScopeWithTaggedName("listener", tags, "listener.test.");
  }

  Ssl::ServerContextSharedPtr createContext(Stats::Scope& scope) {
    return *manager_.createSslServerContext(scope, *config_, nullptr);
  }

  std::string certificateStat(absl::string_view metric) {
    return absl::StrCat("listener.test.ssl.certificate.",
                        config_->tlsCertificates()[0].get().certificateName(), ".", metric);
  }

  std::string caCertificateStat() {
    return absl::StrCat("listener.test.ssl.certificate.",
                        config_->certificateValidationContext()->caCertName(),
                        ".expiration_unix_time_seconds");
  }

  // The name, tag-extracted name and tags of each per-certificate stat in the store.
  std::vector<std::string> certificateStats() {
    std::vector<std::string> stats;
    auto add = [&stats](const Stats::Metric& metric) {
      if (absl::StrContains(metric.name(), "ssl.certificate.")) {
        std::vector<std::string> tags;
        for (const Stats::Tag& tag : metric.tags()) {
          tags.push_back(absl::StrCat(tag.name_, "=", tag.value_));
        }
        stats.push_back(absl::StrCat(metric.name(), " ", metric.tagExtractedName(), " ",
                                     absl::StrJoin(tags, ",")));
      }
    };
    for (const Stats::CounterSharedPtr& counter : thread_local_store_.counters()) {
      add(*counter);
    }
    for (const Stats::GaugeSharedPtr& gauge : thread_local_store_.gauges()) {
      add(*gauge);
    }
    std::sort(stats.begin(), stats.end());
    return stats;
  }

  Stats::SymbolTableImpl symbol_table_;
  Stats::Allocator allocator_{symbol_table_};
  Stats::ThreadLocalStoreImpl thread_local_store_{allocator_};
  std::unique_ptr<ServerContextConfigImpl> config_;
};

INSTANTIATE_TEST_SUITE_P(ExplicitTags, CertificateStatsLifetimeTest, testing::Bool());

// The per-certificate stats are removed with the context, while the scope that the context was
// created in keeps its other stats.
TEST_P(CertificateStatsLifetimeTest, RemovedWithContext) {
  Stats::ScopeSharedPtr listener_scope = createListenerScope();
  Ssl::ServerContextSharedPtr context = createContext(*listener_scope);
  EXPECT_NE(nullptr, TestUtility::findGauge(thread_local_store_,
                                            certificateStat("expiration_unix_time_seconds")));
  EXPECT_NE(nullptr, TestUtility::findCounter(thread_local_store_, certificateStat("selected")));
  EXPECT_NE(nullptr, TestUtility::findGauge(thread_local_store_, caCertificateStat()));

  manager_.removeContext(context);
  context.reset();
  EXPECT_EQ(nullptr, TestUtility::findGauge(thread_local_store_,
                                            certificateStat("expiration_unix_time_seconds")));
  EXPECT_EQ(nullptr, TestUtility::findCounter(thread_local_store_, certificateStat("selected")));
  EXPECT_EQ(nullptr, TestUtility::findGauge(thread_local_store_, caCertificateStat()));
  EXPECT_NE(nullptr, TestUtility::findCounter(thread_local_store_, "listener.test.ssl.handshake"));
}

// A context that replaces another one with the same certificate names, as on an SDS update, shares
// their stats, so the values carry over.
TEST_P(CertificateStatsLifetimeTest, SharedWithReplacingContext) {
  Stats::ScopeSharedPtr listener_scope = createListenerScope();
  Ssl::ServerContextSharedPtr old_context = createContext(*listener_scope);
  TestUtility::findCounter(thread_local_store_, certificateStat("selected"))->inc();

  Ssl::ServerContextSharedPtr new_context = createContext(*listener_scope);
  auto cleanup = cleanUpHelper(new_context);
  manager_.removeContext(old_context);
  old_context.reset();
  const Stats::CounterSharedPtr selected =
      TestUtility::findCounter(thread_local_store_, certificateStat("selected"));
  ASSERT_NE(nullptr, selected);
  EXPECT_EQ(1, selected->value());
  EXPECT_NE(nullptr, TestUtility::findGauge(thread_local_store_,
                                            certificateStat("expiration_unix_time_seconds")));
  EXPECT_NE(nullptr, TestUtility::findGauge(thread_local_store_, caCertificateStat()));
}

TEST_P(CertificateStatsLifetimeTest, KeptWithRuntimeGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.tls_certificate_stats_scope", "false"}});
  Stats::ScopeSharedPtr listener_scope = createListenerScope();
  Ssl::ServerContextSharedPtr context = createContext(*listener_scope);
  manager_.removeContext(context);
  context.reset();
  EXPECT_NE(nullptr, TestUtility::findGauge(thread_local_store_,
                                            certificateStat("expiration_unix_time_seconds")));
  EXPECT_NE(nullptr, TestUtility::findCounter(thread_local_store_, certificateStat("selected")));
  EXPECT_NE(nullptr, TestUtility::findGauge(thread_local_store_, caCertificateStat()));
}

// The per-certificate stats have the same names, tag-extracted names and tags as when they were in
// the scope that the context is created in.
TEST_P(CertificateStatsLifetimeTest, NamesUnchanged) {
  auto stats_with_runtime_guard = [this](bool enabled) {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.tls_certificate_stats_scope", enabled ? "true" : "false"}});
    Stats::ScopeSharedPtr listener_scope = createListenerScope();
    Ssl::ServerContextSharedPtr context = createContext(*listener_scope);
    auto cleanup = cleanUpHelper(context);
    return certificateStats();
  };
  const std::vector<std::string> stats = stats_with_runtime_guard(false);
  EXPECT_EQ(3, stats.size());
  EXPECT_EQ(stats, stats_with_runtime_guard(true));
}

// Certificate-level min > context max produces an effective range that can never negotiate.
// This is caught at server context construction.
TEST_F(SslContextImplTest, CertMinVersionExceedsContextMaxRejected) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_2
      tls_maximum_protocol_version: TLSv1_2
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
      tls_params:
        tls_minimum_protocol_version: TLSv1_3
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  auto ctx = manager_.createSslServerContext(*store_.rootScope(), *cfg, nullptr);
  EXPECT_FALSE(ctx.ok());
  EXPECT_THAT(ctx.status().message(), testing::HasSubstr("effective min protocol version exceeds"));
}

// Certificate-level max < context min produces an effective range that can never negotiate.
TEST_F(SslContextImplTest, CertMaxVersionBelowContextMinRejected) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
      tls_params:
        tls_maximum_protocol_version: TLSv1_2
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  auto ctx = manager_.createSslServerContext(*store_.rootScope(), *cfg, nullptr);
  EXPECT_FALSE(ctx.ok());
  EXPECT_THAT(ctx.status().message(), testing::HasSubstr("effective min protocol version exceeds"));
}

// Invalid certificate-level cipher is rejected at server context construction, not at config parse
// time. This also confirms that an invalid cipher on a client certificate tls_params is not
// rejected (the field is ignored before validation runs).
TEST_F(SslContextImplTest, InvalidCertLevelCipherRejectedAtContextCreation) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
      tls_params:
        cipher_suites: "BOGUS-CIPHER"
        ecdh_curves: "P-256"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  auto ctx = manager_.createSslServerContext(*store_.rootScope(), *cfg, nullptr);
  EXPECT_FALSE(ctx.ok());
  EXPECT_THAT(ctx.status().message(), testing::HasSubstr("Failed to initialize cipher suites"));
}

TEST_F(SslContextImplTest, InvalidCertLevelEcdhCurveRejectedAtContextCreation) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
      tls_params:
        cipher_suites: "ECDHE-RSA-AES128-GCM-SHA256"
        ecdh_curves: "BOGUS-CURVE"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  auto ctx = manager_.createSslServerContext(*store_.rootScope(), *cfg, nullptr);
  EXPECT_FALSE(ctx.ok());
  EXPECT_THAT(ctx.status().message(), testing::HasSubstr("Failed to initialize ECDH curves"));
}

TEST_F(SslContextImplTest, InvalidCertLevelSigAlgRejectedAtContextCreation) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
      tls_params:
        cipher_suites: "ECDHE-RSA-AES128-GCM-SHA256"
        ecdh_curves: "P-256"
        signature_algorithms: "bogus_sigalg"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  auto ctx = manager_.createSslServerContext(*store_.rootScope(), *cfg, nullptr);
  EXPECT_FALSE(ctx.ok());
  EXPECT_THAT(ctx.status().message(),
              testing::HasSubstr("Failed to initialize TLS signature algorithms"));
}

// Invalid certificate-level cipher on a client certificate is accepted: tls_params on client
// certs is cleared before validation runs, so invalid values do not reject the config.
TEST_F(SslContextImplTest, InvalidCertLevelCipherOnClientCertAccepted) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
      tls_params:
        cipher_suites: "BOGUS-CIPHER"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Envoy::Ssl::ClientContextSharedPtr client_ctx;
  EXPECT_LOG_CONTAINS("warning", "tls_params on a client TlsCertificate is not supported",
                      client_ctx = *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(client_ctx);
}

// tls_params on a client certificate is not supported — a warning is logged and the params are
// cleared so context-level params are used instead.
TEST_F(SslContextImplTest, ClientCertTlsParamsWarns) {
  const std::string yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
      tls_params:
        cipher_suites: "ECDHE-RSA-AES128-GCM-SHA256"
        ecdh_curves: "P-256"
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), tls_context);
  auto cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Envoy::Ssl::ClientContextSharedPtr client_ctx;
  EXPECT_LOG_CONTAINS("warning", "tls_params on a client TlsCertificate is not supported",
                      client_ctx = *manager_.createSslClientContext(*store_.rootScope(), *cfg));
  auto cleanup = cleanUpHelper(client_ctx);
}

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
