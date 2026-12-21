#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "envoy/common/platform.h"
#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/listener/v3/listener_components.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/network/transport_socket.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/empty_string.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/json/json_loader.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/listen_socket_impl.h"
#include "source/common/network/tcp_listener_impl.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/network/utility.h"
#include "source/common/ssl/ssl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/tls/client_context_impl.h"
#include "source/common/tls/client_ssl_socket.h"
#include "source/common/tls/context_config_impl.h"
#include "source/common/tls/context_impl.h"
#include "source/common/tls/private_key/private_key_manager_impl.h"
#include "source/common/tls/server_context_config_impl.h"
#include "source/common/tls/server_ssl_socket.h"

#include "test/common/tls/cert_validator/timed_cert_validator.h"
#include "test/common/tls/ssl_certs_test.h"
#include "test/common/tls/test_data/ca_cert_info.h"
#include "test/common/tls/test_data/extensions_cert_info.h"
#include "test/common/tls/test_data/intermediate_ca_cert_info.h"
#include "test/common/tls/test_data/no_san_cert_info.h"
#include "test/common/tls/test_data/password_protected_cert_info.h"
#include "test/common/tls/test_data/san_dns2_cert_info.h"
#include "test/common/tls/test_data/san_dns3_cert_info.h"
#include "test/common/tls/test_data/san_dns4_cert_info.h"
#include "test/common/tls/test_data/san_dns_cert_info.h"
#include "test/common/tls/test_data/san_dns_ecdsa_1_cert_info.h"
#include "test/common/tls/test_data/san_dns_ecdsa_p384_1_cert_info.h"
#include "test/common/tls/test_data/san_dns_ed25519_1_cert_info.h"
#include "test/common/tls/test_data/san_dns_rsa_1_cert_info.h"
#include "test/common/tls/test_data/san_dns_rsa_2_cert_info.h"
#include "test/common/tls/test_data/san_dns_rsa_4096_1_cert_info.h"
#include "test/common/tls/test_data/san_multiple_dns_1_cert_info.h"
#include "test/common/tls/test_data/san_multiple_dns_cert_info.h"
#include "test/common/tls/test_data/san_uri_cert_info.h"
#include "test/common/tls/test_data/san_wildcard_dns_cert_info.h"
#include "test/common/tls/test_data/san_wildcard_dns_rsa_4096_cert_info.h"
#include "test/common/tls/test_data/selfsigned_cert_info.h"
#include "test/common/tls/test_data/selfsigned_ecdsa_p256_cert_info.h"
#include "test/common/tls/test_data/selfsigned_ecdsa_p384_cert_info.h"
#include "test/common/tls/test_data/selfsigned_ecdsa_p521_cert_info.h"
#include "test/common/tls/test_data/selfsigned_rsa_3072_cert_info.h"
#include "test/common/tls/test_data/selfsigned_rsa_4096_cert_info.h"
#include "test/common/tls/test_private_key_method_provider.h"
#include "test/mocks/buffer/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/network/io_handle.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/registry.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "openssl/crypto.h"
#include "openssl/ssl.h"

using testing::_;
using testing::ContainsRegex;
using testing::DoAll;
using testing::InSequence;
using testing::Invoke;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;
using testing::StrictMock;

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {

// Test peer that exposes private members of SslSocket for targeted regression tests
// of drainErrorQueue's selection logic.
class SslSocketPeer {
public:
  static void drainErrorQueue(SslSocket& socket) { socket.drainErrorQueue(); }
  static const std::optional<Api::IoError::IoErrorCode>& detectedIoError(const SslSocket& socket) {
    return socket.detected_io_error_;
  }
  static absl::string_view failureReason(const SslSocket& socket) { return socket.failure_reason_; }
};

class ClientContextImplPeer {
public:
  // Test peer for SNI-scoped client session cache behavior. The cache is a
  // private implementation detail, so tests use this friend rather than making
  // production cache accessors public.
  static std::shared_ptr<ClientContextImpl>
  getClientContextImpl(ClientSslSocketFactory& client_ssl_socket_factory) {
    return std::dynamic_pointer_cast<ClientContextImpl>(client_ssl_socket_factory.sslCtx());
  }

  // BoringSSL treats TLS 1.3 sessions as single-use and older sessions as reusable, so the
  // protocol version selects which cache path a synthetic session exercises.
  static SSL_SESSION* newSession(SSL* ssl, uint16_t protocol_version = TLS1_2_VERSION) {
    SSL_SESSION* session = SSL_SESSION_new(SSL_get_SSL_CTX(ssl));
    RELEASE_ASSERT(session != nullptr, "");
    RELEASE_ASSERT(SSL_SESSION_set_protocol_version(session, protocol_version) == 1, "");
    return session;
  }

  static int newSessionKey(ClientContextImpl& context, SSL* ssl, SSL_SESSION* session) {
    return context.newSessionKey(ssl, session);
  }

  static std::vector<std::string> cachedSniNames(ClientContextImpl& context) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    std::vector<std::string> names;
    names.reserve(context.session_keys_by_sni_.size());
    for (const auto& entry : context.session_keys_by_sni_) {
      names.push_back(entry.first);
    }
    return names;
  }

  static bool hasCachedSni(ClientContextImpl& context, absl::string_view sni) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    return context.session_keys_by_sni_.contains(sni);
  }

  static size_t cachedSessionCount(ClientContextImpl& context, absl::string_view sni) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    auto it = context.session_keys_by_sni_.find(sni);
    return it == context.session_keys_by_sni_.end() ? 0 : it->second.sessions.size();
  }

  static SSL_SESSION* cachedSession(ClientContextImpl& context, absl::string_view sni) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    auto it = context.session_keys_by_sni_.find(sni);
    return it != context.session_keys_by_sni_.end() && !it->second.sessions.empty()
               ? it->second.sessions.front()->session.get()
               : nullptr;
  }

  static size_t cachedSniSessionCount(ClientContextImpl& context) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    return context.session_keys_lru_.size();
  }

  static bool hasCachedEndpoint(ClientContextImpl& context, absl::string_view sni,
                                absl::string_view endpoint) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    auto sni_it = context.session_keys_by_sni_.find(sni);
    return sni_it != context.session_keys_by_sni_.end() &&
           sni_it->second.sessions_by_endpoint.contains(endpoint);
  }

  static size_t cachedEndpointSessionCount(ClientContextImpl& context, absl::string_view sni,
                                           absl::string_view endpoint) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    auto sni_it = context.session_keys_by_sni_.find(sni);
    if (sni_it == context.session_keys_by_sni_.end()) {
      return 0;
    }
    auto endpoint_it = sni_it->second.sessions_by_endpoint.find(endpoint);
    return endpoint_it == sni_it->second.sessions_by_endpoint.end() ? 0
                                                                    : endpoint_it->second.size();
  }

  static SSL_SESSION* cachedEndpointSession(ClientContextImpl& context, absl::string_view sni,
                                            absl::string_view endpoint) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    auto sni_it = context.session_keys_by_sni_.find(sni);
    if (sni_it == context.session_keys_by_sni_.end()) {
      return nullptr;
    }
    auto endpoint_it = sni_it->second.sessions_by_endpoint.find(endpoint);
    return endpoint_it != sni_it->second.sessions_by_endpoint.end()
               ? endpoint_it->second.front()->session.get()
               : nullptr;
  }

  // Checks that every cached session is linked exactly once into its SNI and endpoint index,
  // that no index bucket is empty, and that each index keeps the global most recently used order.
  static testing::AssertionResult indexesConsistent(ClientContextImpl& context) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    absl::flat_hash_map<const ClientContextImpl::SessionCacheEntry*, size_t> recency;
    size_t rank = 0;
    for (auto entry = context.session_keys_lru_.begin(); entry != context.session_keys_lru_.end();
         ++entry) {
      recency[&*entry] = rank++;
      auto sni_it = context.session_keys_by_sni_.find(entry->key.sni);
      if (sni_it == context.session_keys_by_sni_.end()) {
        return testing::AssertionFailure() << "missing SNI bucket for " << entry->key.sni;
      }
      if (*entry->sni_position != entry) {
        return testing::AssertionFailure() << "stale SNI position for " << entry->key.sni;
      }
      if (!sni_it->second.sessions_by_endpoint.contains(entry->key.endpoint)) {
        return testing::AssertionFailure()
               << "missing endpoint bucket for " << entry->key.sni << "/" << entry->key.endpoint;
      }
      if (*entry->endpoint_position != entry) {
        return testing::AssertionFailure()
               << "stale endpoint position for " << entry->key.sni << "/" << entry->key.endpoint;
      }
    }

    auto check_index = [&](const ClientContextImpl::SessionIndexList& index,
                           absl::string_view name) -> testing::AssertionResult {
      if (index.empty()) {
        return testing::AssertionFailure() << "empty index bucket " << name;
      }
      size_t previous_rank = 0;
      bool first = true;
      for (const auto& entry : index) {
        const size_t entry_rank = recency.at(&*entry);
        if (!first && entry_rank <= previous_rank) {
          return testing::AssertionFailure() << "index " << name << " is out of recency order";
        }
        previous_rank = entry_rank;
        first = false;
      }
      return testing::AssertionSuccess();
    };

    size_t sni_indexed = 0;
    size_t endpoint_indexed = 0;
    for (const auto& [sni, bucket] : context.session_keys_by_sni_) {
      if (auto result = check_index(bucket.sessions, sni); !result) {
        return result;
      }
      sni_indexed += bucket.sessions.size();
      for (const auto& [endpoint, sessions] : bucket.sessions_by_endpoint) {
        if (auto result = check_index(sessions, absl::StrCat(sni, "/", endpoint)); !result) {
          return result;
        }
        endpoint_indexed += sessions.size();
      }
    }
    if (sni_indexed != rank || endpoint_indexed != rank) {
      return testing::AssertionFailure()
             << "indexed " << sni_indexed << " by SNI and " << endpoint_indexed
             << " by endpoint, but " << rank << " sessions are cached";
    }
    return testing::AssertionSuccess();
  }

  static size_t cachedContextSessionCount(ClientContextImpl& context) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    return context.session_keys_.size();
  }

  static SSL_SESSION* cachedContextSession(ClientContextImpl& context) {
    absl::WriterMutexLock lock(context.session_keys_mu_);
    return context.session_keys_.empty() ? nullptr : context.session_keys_.front().get();
  }
};

namespace {

using TlsParameters = envoy::extensions::transport_sockets::tls::v3::TlsParameters;

/**
 * A base class to hold the options for testUtil() and testUtilV2().
 */
class TestUtilOptionsBase {
public:
  const std::vector<std::string>& expectedClientCertUri() const {
    return expected_client_cert_uri_;
  }
  const std::vector<std::string>& expectedClientCertIpSans() const {
    return expected_client_cert_ip_sans_;
  }
  const std::vector<std::string>& expectedClientCertEmailSans() const {
    return expected_client_cert_email_sans_;
  }
  const std::vector<std::string>& expectedClientCertOthernameSans() const {
    return expected_client_cert_othername_sans_;
  }
  const std::string& expectedServerStats() const { return expected_server_stats_; }
  bool expectSuccess() const { return expect_success_; }
  Network::Address::IpVersion version() const { return version_; }
  const std::optional<TlsParameters::TlsProtocol>& clientTlsVersion() const {
    return client_tls_version_;
  }
  // On failure, whether the client completes its handshake before the connection is closed. Failure
  // tests only limit the client to TLS 1.3 when the server rejects the client certificate, and with
  // TLS 1.3 the client completes its handshake before the server validates the client certificate.
  bool expectClientConnectedBeforeFailure() const {
    return client_tls_version_ == TlsParameters::TLSv1_3;
  }

protected:
  TestUtilOptionsBase(bool expect_success, Network::Address::IpVersion version)
      : expect_success_(expect_success), version_(version) {}

  void setExpectedClientCertUri(const std::string& expected_client_cert_uri) {
    expected_client_cert_uri_ = {expected_client_cert_uri};
  }

  void setExpectedClientIpSans(const std::vector<std::string>& expected_client_ip_sans) {
    expected_client_cert_ip_sans_ = expected_client_ip_sans;
  }

  void setExpectedClientEmailSans(const std::vector<std::string>& expected_client_email_sans) {
    expected_client_cert_email_sans_ = expected_client_email_sans;
  }

  void
  setExpectedClientOthernameSans(const std::vector<std::string>& expected_client_othername_sans) {
    expected_client_cert_othername_sans_ = expected_client_othername_sans;
  }

  void setExpectedServerStats(const std::string& expected_server_stats) {
    expected_server_stats_ = expected_server_stats;
  }

  // Limits the client to a single TLS version.
  void setClientTlsVersion(TlsParameters::TlsProtocol tls_version) {
    client_tls_version_ = tls_version;
  }

private:
  const bool expect_success_;
  const Network::Address::IpVersion version_;

  std::string expected_server_stats_;
  std::vector<std::string> expected_client_cert_uri_;
  std::vector<std::string> expected_client_cert_ip_sans_;
  std::vector<std::string> expected_client_cert_email_sans_;
  std::vector<std::string> expected_client_cert_othername_sans_;
  std::optional<TlsParameters::TlsProtocol> client_tls_version_;
};

// Applies the TLS version from TestUtilOptionsBase::clientTlsVersion(), if any, to the client.
void applyClientTlsVersion(
    const TestUtilOptionsBase& options,
    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext& client_tls_context) {
  if (options.clientTlsVersion().has_value()) {
    auto* tls_params = client_tls_context.mutable_common_tls_context()->mutable_tls_params();
    tls_params->set_tls_minimum_protocol_version(*options.clientTlsVersion());
    tls_params->set_tls_maximum_protocol_version(*options.clientTlsVersion());
  }
}

/**
 * A class to hold the options for testUtil().
 */
class TestUtilOptions : public TestUtilOptionsBase {
public:
  TestUtilOptions(const std::string& client_ctx_yaml, const std::string& server_ctx_yaml,
                  bool expect_success, Network::Address::IpVersion version)
      : TestUtilOptionsBase(expect_success, version), client_ctx_yaml_(client_ctx_yaml),
        server_ctx_yaml_(server_ctx_yaml) {
    if (expect_success) {
      setExpectedServerStats("ssl.handshake");
    } else {
      setExpectedServerStats("ssl.fail_verify_error");
    }
  }

  const std::string& clientCtxYaml() const { return client_ctx_yaml_; }
  const std::string& serverCtxYaml() const { return server_ctx_yaml_; }

  TestUtilOptions& setExpectedServerStats(const std::string& expected_server_stats) {
    TestUtilOptionsBase::setExpectedServerStats(expected_server_stats);
    return *this;
  }

  TestUtilOptions& setClientTlsVersion(TlsParameters::TlsProtocol tls_version) {
    TestUtilOptionsBase::setClientTlsVersion(tls_version);
    return *this;
  }

  bool expectNoCert() const { return expect_no_cert_; }

  TestUtilOptions& setExpectNoCert() {
    expect_no_cert_ = true;
    return *this;
  }

  bool expectNoCertChain() const { return expect_no_cert_chain_; }

  TestUtilOptions& setExpectNoCertChain() {
    expect_no_cert_chain_ = true;
    return *this;
  }

  TestUtilOptions& setExpectedClientCertUri(const std::string& expected_client_cert_uri) {
    TestUtilOptionsBase::setExpectedClientCertUri(expected_client_cert_uri);
    return *this;
  }

  TestUtilOptions& setExpectedSha256Digest(const std::string& expected_sha256_digest) {
    expected_sha256_digest_ = expected_sha256_digest;
    return *this;
  }

  const std::string& expectedSha256Digest() const { return expected_sha256_digest_; }

  TestUtilOptions& setExpectedSha256Digests(std::vector<std::string>& expected_sha256_digests) {
    expected_sha256_digests_ = expected_sha256_digests;
    return *this;
  }
  const std::vector<std::string> expectedSha256Digests() const { return expected_sha256_digests_; }

  TestUtilOptions& setExpectedSha1Digest(const std::string& expected_sha1_digest) {
    expected_sha1_digest_ = expected_sha1_digest;
    return *this;
  }

  const std::string& expectedSha1Digest() const { return expected_sha1_digest_; }

  TestUtilOptions& setExpectedSha1Digests(std::vector<std::string>& expected_sha1_digests) {
    expected_sha1_digests_ = expected_sha1_digests;
    return *this;
  }

  const std::vector<std::string> expectedSha1Digests() const { return expected_sha1_digests_; }

  TestUtilOptions& setExpectedLocalUri(const std::string& expected_local_uri) {
    expected_local_uri_ = {expected_local_uri};
    return *this;
  }

  const std::vector<std::string>& expectedLocalUri() const { return expected_local_uri_; }

  TestUtilOptions& setExpectedLocalDns(const std::string& expected_local_dns) {
    expected_local_dns_ = {expected_local_dns};
    return *this;
  }

  const std::vector<std::string>& expectedLocalDns() const { return expected_local_dns_; }

  TestUtilOptions& setExpectedLocalIp(const std::string& expected_local_ip) {
    expected_local_ip_ = {expected_local_ip};
    return *this;
  }

  const std::vector<std::string>& expectedLocalIp() const { return expected_local_ip_; }

  TestUtilOptions& setExpectedLocalEmail(const std::string& expected_local_email) {
    expected_local_email_ = {expected_local_email};
    return *this;
  }

  const std::vector<std::string>& expectedLocalEmail() const { return expected_local_email_; }

  TestUtilOptions& setExpectedLocalOthername(const std::string& expected_local_othername) {
    expected_local_othername_ = {expected_local_othername};
    return *this;
  }

  const std::vector<std::string>& expectedLocalOthername() const {
    return expected_local_othername_;
  }

  TestUtilOptions& setExpectedSerialNumber(const std::string& expected_serial_number) {
    expected_serial_number_ = expected_serial_number;
    return *this;
  }

  const std::string& expectedSerialNumber() const { return expected_serial_number_; }

  TestUtilOptions& setExpectedSerialNumbers(std::vector<std::string>& expected_serial_numbers) {
    expected_serial_numbers_ = expected_serial_numbers;
    return *this;
  }

  const std::vector<std::string> expectedSerialNumbers() const { return expected_serial_numbers_; }

  TestUtilOptions& setExpectedPeerIssuer(const std::string& expected_peer_issuer) {
    expected_peer_issuer_ = expected_peer_issuer;
    return *this;
  }

  const std::string& expectedPeerIssuer() const { return expected_peer_issuer_; }

  TestUtilOptions&
  setExpectedSha256PeerCertificateIssuerDigest(const std::string& expected_issuer_hash) {
    expected_issuer_peer_certificate_hash_ = expected_issuer_hash;
    return *this;
  }

  const std::string& expectedSha256PeerCertificateIssuerDigest() const {
    return expected_issuer_peer_certificate_hash_;
  }

  TestUtilOptions&
  setExpectedSerialNumberPeerCertificateIssuer(const std::string& expected_issuer_serial) {
    expected_issuer_peer_certificate_serial_ = expected_issuer_serial;
    return *this;
  }

  const std::string& expectedSerialNumberPeerCertificateIssuer() const {
    return expected_issuer_peer_certificate_serial_;
  }

  TestUtilOptions& setExpectEmptyPeerCertificateIssuer() {
    expect_empty_peer_certificate_issuer_ = true;
    return *this;
  }

  bool expectEmptyPeerCertificateIssuer() const { return expect_empty_peer_certificate_issuer_; }

  TestUtilOptions& setExpectedPeerSubject(const std::string& expected_peer_subject) {
    expected_peer_subject_ = expected_peer_subject;
    return *this;
  }

  const std::string& expectedPeerSubject() const { return expected_peer_subject_; }

  TestUtilOptions&
  setExpectedParsedPeerSubject(Ssl::ParsedX509NamePtr&& expected_parsed_peer_subject) {
    expected_parsed_peer_subject_ = std::move(expected_parsed_peer_subject);
    return *this;
  }

  const Ssl::ParsedX509NamePtr& expectedParsedPeerSubject() const {
    return expected_parsed_peer_subject_;
  }

  TestUtilOptions& setExpectedLocalSubject(const std::string& expected_local_subject) {
    expected_local_subject_ = expected_local_subject;
    return *this;
  }

  const std::string& expectedLocalSubject() const { return expected_local_subject_; }

  TestUtilOptions& setExpectedPeerOids(const std::vector<std::string>& expected_peer_oids) {
    expected_peer_oids_ = expected_peer_oids;
    return *this;
  }

  const std::vector<std::string>& expectedPeerOids() const { return expected_peer_oids_; }

  TestUtilOptions& setExpectedLocalOids(const std::vector<std::string>& expected_local_oids) {
    expected_local_oids_ = expected_local_oids;
    return *this;
  }

  const std::vector<std::string>& expectedLocalOids() const { return expected_local_oids_; }

  TestUtilOptions& setExpectedPeerCert(const std::string& expected_peer_cert) {
    expected_peer_cert_ = expected_peer_cert;
    return *this;
  }

  const std::string& expectedPeerCert() const { return expected_peer_cert_; }

  TestUtilOptions& setExpectedPeerCertChain(const std::string& expected_peer_cert_chain) {
    expected_peer_cert_chain_ = expected_peer_cert_chain;
    return *this;
  }

  const std::string& expectedPeerCertChain() const { return expected_peer_cert_chain_; }

  TestUtilOptions&
  setExpectedValidatedPeerCertChain(const std::string& expected_validated_peer_cert_chain) {
    expected_validated_peer_cert_chain_ = expected_validated_peer_cert_chain;
    return *this;
  }

  const std::string& expectedValidatedPeerCertChain() const {
    return expected_validated_peer_cert_chain_;
  }

  TestUtilOptions& setExpectedValidFromTimePeerCert(const std::string& expected_valid_from) {
    expected_valid_from_peer_cert_ = expected_valid_from;
    return *this;
  }

  const std::string& expectedValidFromTimePeerCert() const {
    return expected_valid_from_peer_cert_;
  }

  TestUtilOptions& setExpectedExpirationTimePeerCert(const std::string& expected_expiration) {
    expected_expiration_peer_cert_ = expected_expiration;
    return *this;
  }

  const std::string& expectedExpirationTimePeerCert() const {
    return expected_expiration_peer_cert_;
  }

  TestUtilOptions& setPrivateKeyMethodExpected(bool expected_method) {
    expect_private_key_method_ = expected_method;
    return *this;
  }

  bool expectedPrivateKeyMethod() const { return expect_private_key_method_; }

  TestUtilOptions& setExpectedServerCloseEvent(Network::ConnectionEvent expected_event) {
    expected_server_close_event_ = expected_event;
    return *this;
  }

  Network::ConnectionEvent expectedServerCloseEvent() const { return expected_server_close_event_; }

  TestUtilOptions& setExpectedOcspResponse(const std::string& expected_ocsp_response) {
    expected_ocsp_response_ = expected_ocsp_response;
    return *this;
  }

  const std::string& expectedOcspResponse() const { return expected_ocsp_response_; }

  TestUtilOptions& enableOcspStapling() {
    ocsp_stapling_enabled_ = true;
    return *this;
  }

  bool ocspStaplingEnabled() const { return ocsp_stapling_enabled_; }

  TestUtilOptions& setExpectedTransportFailureReasonContains(
      const std::string& expected_transport_failure_reason_contains) {
    expected_transport_failure_reason_contains_ = expected_transport_failure_reason_contains;
    return *this;
  }

  const std::string& expectedTransportFailureReasonContains() const {
    return expected_transport_failure_reason_contains_;
  }

  TestUtilOptions& setNotExpectedClientStats(const std::string& stat) {
    not_expected_client_stats_ = stat;
    return *this;
  }
  const std::string& notExpectedClientStats() const { return not_expected_client_stats_; }

  TestUtilOptions& setNotExpectedServerStats(const std::string& stat) {
    not_expected_server_stats_ = stat;
    return *this;
  }
  const std::string& notExpectedServerStats() const { return not_expected_server_stats_; }

  TestUtilOptions& setExpectedVerifyErrorCode(int code) {
    expected_verify_error_code_ = code;
    return *this;
  }

  int expectedVerifyErrorCode() const { return expected_verify_error_code_; }

  TestUtilOptions& setExpectedSni(absl::string_view expected_sni) {
    expected_sni_ = std::string(expected_sni);
    return *this;
  }

  const std::string& expectedSni() const { return expected_sni_; }

private:
  const std::string client_ctx_yaml_;
  const std::string server_ctx_yaml_;

  bool expect_no_cert_{false};
  bool expect_no_cert_chain_{false};
  bool expect_private_key_method_{false};
  bool expect_empty_peer_certificate_issuer_{false};
  NiceMock<Runtime::MockLoader> runtime_;
  Network::ConnectionEvent expected_server_close_event_{Network::ConnectionEvent::RemoteClose};
  std::string expected_sha256_digest_;
  std::vector<std::string> expected_sha256_digests_;
  std::string expected_sha1_digest_;
  std::vector<std::string> expected_sha1_digests_;
  std::vector<std::string> expected_local_uri_;
  std::vector<std::string> expected_local_dns_;
  std::vector<std::string> expected_local_ip_;
  std::vector<std::string> expected_local_email_;
  std::vector<std::string> expected_local_othername_;
  std::string expected_serial_number_;
  std::vector<std::string> expected_serial_numbers_;
  std::string expected_peer_issuer_;
  std::string expected_issuer_peer_certificate_hash_;
  std::string expected_issuer_peer_certificate_serial_;
  std::string expected_peer_subject_;
  Ssl::ParsedX509NamePtr expected_parsed_peer_subject_;
  std::string expected_local_subject_;
  std::vector<std::string> expected_peer_oids_;
  std::vector<std::string> expected_local_oids_;
  std::string expected_peer_cert_;
  std::string expected_peer_cert_chain_;
  std::string expected_validated_peer_cert_chain_;
  std::string expected_valid_from_peer_cert_;
  std::string expected_expiration_peer_cert_;
  std::string expected_ocsp_response_;
  bool ocsp_stapling_enabled_{false};
  std::string expected_transport_failure_reason_contains_;
  std::string not_expected_client_stats_;
  std::string not_expected_server_stats_;
  int expected_verify_error_code_{-1};
  std::string expected_sni_;
};

Network::ListenerPtr createListener(Network::SocketSharedPtr&& socket,
                                    Network::TcpListenerCallbacks& cb, Runtime::Loader& runtime,
                                    const Network::ListenerConfig& listener_config,
                                    Server::ThreadLocalOverloadStateOptRef overload_state,
                                    Random::RandomGenerator& rng, Event::Dispatcher& dispatcher) {
  return std::make_unique<Network::TcpListenerImpl>(
      dispatcher, rng, runtime, socket, cb, listener_config.bindToPort(),
      listener_config.ignoreGlobalConnLimit(), listener_config.shouldBypassOverloadManager(),
      listener_config.maxConnectionsToAcceptPerSocketEvent(), overload_state);
}

void testUtil(const TestUtilOptions& options) {
  Event::SimulatedTimeSystem time_system;

  Stats::TestUtil::TestStore server_stats_store;
  Api::ApiPtr server_api = Api::createApiForTest(server_stats_store, time_system);
  NiceMock<Runtime::MockLoader> runtime;
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  ON_CALL(transport_socket_factory_context.server_context_, api())
      .WillByDefault(ReturnRef(*server_api));

  // For private key method testing.
  NiceMock<Ssl::MockContextManager> context_manager;
  Extensions::PrivateKeyMethodProvider::TestPrivateKeyMethodFactory test_factory;
  Registry::InjectFactory<Ssl::PrivateKeyMethodProviderInstanceFactory>
      test_private_key_method_factory(test_factory);
  PrivateKeyMethodManagerImpl private_key_method_manager;
  if (options.expectedPrivateKeyMethod()) {
    EXPECT_CALL(transport_socket_factory_context.server_context_, sslContextManager())
        .WillOnce(ReturnRef(context_manager))
        .WillRepeatedly(ReturnRef(context_manager));
    EXPECT_CALL(context_manager, privateKeyMethodManager())
        .WillOnce(ReturnRef(private_key_method_manager))
        .WillRepeatedly(ReturnRef(private_key_method_manager));
  }

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(options.serverCtxYaml()),
                            server_tls_context);
  auto server_cfg =
      THROW_OR_RETURN_VALUE(ServerContextConfigImpl::create(
                                server_tls_context, transport_socket_factory_context, {}, false),
                            std::unique_ptr<ServerContextConfigImpl>);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Event::DispatcherPtr dispatcher = server_api->allocateDispatcher("test_thread");
  auto server_ssl_socket_factory =
      THROW_OR_RETURN_VALUE(ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                           *server_stats_store.rootScope()),
                            std::unique_ptr<ServerSslSocketFactory>);

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(options.version()));
  Network::MockTcpListenerCallbacks callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      createListener(socket, callbacks, runtime, listener_config, overload_state,
                     server_api->randomGenerator(), *dispatcher);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(options.clientCtxYaml()),
                            client_tls_context);
  applyClientTlsVersion(options, client_tls_context);

  Stats::TestUtil::TestStore client_stats_store;
  Api::ApiPtr client_api = Api::createApiForTest(client_stats_store, time_system);
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*client_api));

  auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    auto ssl_socket = server_ssl_socket_factory->createDownstreamTransportSocket();
    // configureInitialCongestionWindow is an unimplemented empty function, this is just to
    // increase code coverage.
    ssl_socket->configureInitialCongestionWindow(100, std::chrono::microseconds(123));
    server_connection =
        dispatcher->createServerConnection(std::move(socket), std::move(ssl_socket), stream_info);
    server_connection->addConnectionCallbacks(server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  if (options.ocspStaplingEnabled()) {
    const SslHandshakerImpl* ssl_socket =
        dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
    SSL_enable_ocsp_stapling(ssl_socket->ssl());
  }

  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  size_t connect_count = 0;
  auto connect_second_time = [&]() {
    if (++connect_count == 2) {
      if (!options.expectedSha256Digest().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedSha256Digest(),
                  server_connection->ssl()->sha256PeerCertificateDigest());
        EXPECT_EQ(options.expectedSha256Digest(),
                  server_connection->ssl()->sha256PeerCertificateDigest());
      }
      if (!options.expectedSha256Digests().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedSha256Digests(),
                  server_connection->ssl()->sha256PeerCertificateChainDigests());
        EXPECT_EQ(options.expectedSha256Digests(),
                  server_connection->ssl()->sha256PeerCertificateChainDigests());
      }
      if (!options.expectedSha1Digest().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedSha1Digest(),
                  server_connection->ssl()->sha1PeerCertificateDigest());
        EXPECT_EQ(options.expectedSha1Digest(),
                  server_connection->ssl()->sha1PeerCertificateDigest());
      }
      if (!options.expectedSha1Digests().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedSha1Digests(),
                  server_connection->ssl()->sha1PeerCertificateChainDigests());
        EXPECT_EQ(options.expectedSha1Digests(),
                  server_connection->ssl()->sha1PeerCertificateChainDigests());
      }
      // Assert twice to ensure a cached value is returned and still valid.
      EXPECT_EQ(options.expectedClientCertUri(), server_connection->ssl()->uriSanPeerCertificate());
      EXPECT_EQ(options.expectedClientCertUri(), server_connection->ssl()->uriSanPeerCertificate());

      for (const auto& san : options.expectedClientCertUri()) {
        StringSanMatcher matcher(GEN_URI, TestUtility::createExactMatcher(san),
                                 server_factory_context);
        EXPECT_TRUE(server_connection->ssl()->peerCertificateSanMatches(matcher));
      }

      DnsExactStringSanMatcher never_match("this string will never match a SAN");
      EXPECT_FALSE(server_connection->ssl()->peerCertificateSanMatches(never_match));

      if (!options.expectedLocalUri().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedLocalUri(), server_connection->ssl()->uriSanLocalCertificate());
        EXPECT_EQ(options.expectedLocalUri(), server_connection->ssl()->uriSanLocalCertificate());
      }

      if (!options.expectedLocalDns().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedLocalDns(), server_connection->ssl()->dnsSansLocalCertificate());
        EXPECT_EQ(options.expectedLocalDns(), server_connection->ssl()->dnsSansLocalCertificate());
      }

      if (!options.expectedLocalIp().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedLocalIp(), server_connection->ssl()->ipSansLocalCertificate());
        EXPECT_EQ(options.expectedLocalIp(), server_connection->ssl()->ipSansLocalCertificate());
      }

      if (!options.expectedLocalEmail().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedLocalEmail(),
                  server_connection->ssl()->emailSansLocalCertificate());
        EXPECT_EQ(options.expectedLocalEmail(),
                  server_connection->ssl()->emailSansLocalCertificate());
      }

      if (!options.expectedLocalOthername().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedLocalOthername(),
                  server_connection->ssl()->othernameSansLocalCertificate());
        EXPECT_EQ(options.expectedLocalOthername(),
                  server_connection->ssl()->othernameSansLocalCertificate());
      }

      EXPECT_EQ(options.expectedSerialNumber(),
                server_connection->ssl()->serialNumberPeerCertificate());
      EXPECT_EQ(options.expectedSerialNumber(),
                server_connection->ssl()->serialNumberPeerCertificate());
      if (!options.expectedSerialNumbers().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedSerialNumbers(),
                  server_connection->ssl()->serialNumbersPeerCertificates());
        EXPECT_EQ(options.expectedSerialNumbers(),
                  server_connection->ssl()->serialNumbersPeerCertificates());
      }
      if (!options.expectedPeerIssuer().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedPeerIssuer(), server_connection->ssl()->issuerPeerCertificate());
        EXPECT_EQ(options.expectedPeerIssuer(), server_connection->ssl()->issuerPeerCertificate());
      }
      if (!options.expectedSha256PeerCertificateIssuerDigest().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedSha256PeerCertificateIssuerDigest(),
                  server_connection->ssl()->sha256PeerCertificateIssuerDigest());
        EXPECT_EQ(options.expectedSha256PeerCertificateIssuerDigest(),
                  server_connection->ssl()->sha256PeerCertificateIssuerDigest());
      }
      if (!options.expectedSerialNumberPeerCertificateIssuer().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedSerialNumberPeerCertificateIssuer(),
                  server_connection->ssl()->serialNumberPeerCertificateIssuer());
        EXPECT_EQ(options.expectedSerialNumberPeerCertificateIssuer(),
                  server_connection->ssl()->serialNumberPeerCertificateIssuer());
      }
      if (options.expectEmptyPeerCertificateIssuer()) {
        EXPECT_EQ("", server_connection->ssl()->sha256PeerCertificateIssuerDigest());
        EXPECT_EQ("", server_connection->ssl()->serialNumberPeerCertificateIssuer());
      }
      if (!options.expectedPeerSubject().empty()) {
        EXPECT_EQ(options.expectedPeerSubject(),
                  server_connection->ssl()->subjectPeerCertificate());
        EXPECT_EQ(options.expectedPeerSubject(),
                  server_connection->ssl()->subjectPeerCertificate());
      }

      if (options.expectedParsedPeerSubject()) {
        const auto& subject = server_connection->ssl()->parsedSubjectPeerCertificate();
        EXPECT_EQ(options.expectedParsedPeerSubject()->commonName_, subject->commonName_);
        EXPECT_EQ(options.expectedParsedPeerSubject()->organizationName_,
                  subject->organizationName_);
        // Assert twice to ensure a cached value is returned and still valid.
        const auto& subject2 = server_connection->ssl()->parsedSubjectPeerCertificate();
        EXPECT_EQ(options.expectedParsedPeerSubject()->commonName_, subject2->commonName_);
        EXPECT_EQ(options.expectedParsedPeerSubject()->organizationName_,
                  subject2->organizationName_);
      }
      if (!options.expectedLocalSubject().empty()) {
        EXPECT_EQ(options.expectedLocalSubject(),
                  server_connection->ssl()->subjectLocalCertificate());
        EXPECT_EQ(options.expectedLocalSubject(),
                  server_connection->ssl()->subjectLocalCertificate());
      }
      if (!options.expectedPeerOids().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_THAT(
            options.expectedPeerOids(),
            testing::UnorderedElementsAreArray(server_connection->ssl()->oidsPeerCertificate()));
        EXPECT_THAT(
            options.expectedPeerOids(),
            testing::UnorderedElementsAreArray(server_connection->ssl()->oidsPeerCertificate()));
      }
      if (!options.expectedLocalOids().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_THAT(
            options.expectedLocalOids(),
            testing::UnorderedElementsAreArray(server_connection->ssl()->oidsLocalCertificate()));
        EXPECT_THAT(
            options.expectedLocalOids(),
            testing::UnorderedElementsAreArray(server_connection->ssl()->oidsLocalCertificate()));
      }
      if (!options.expectedPeerCert().empty()) {
        std::string urlencoded = absl::StrReplaceAll(
            options.expectedPeerCert(),
            {{"\r", ""}, {"\n", "%0A"}, {" ", "%20"}, {"+", "%2B"}, {"/", "%2F"}, {"=", "%3D"}});
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(urlencoded, server_connection->ssl()->urlEncodedPemEncodedPeerCertificate());
        EXPECT_EQ(urlencoded, server_connection->ssl()->urlEncodedPemEncodedPeerCertificate());

        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedPeerCert(),
                  server_connection->ssl()->pemEncodedPeerCertificate());
        EXPECT_EQ(options.expectedPeerCert(),
                  server_connection->ssl()->pemEncodedPeerCertificate());
      }
      if (!options.expectedPeerCertChain().empty()) {
        std::string cert_chain = absl::StrReplaceAll(
            options.expectedPeerCertChain(),
            {{"\r", ""}, {"\n", "%0A"}, {" ", "%20"}, {"+", "%2B"}, {"/", "%2F"}, {"=", "%3D"}});
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(cert_chain, server_connection->ssl()->urlEncodedPemEncodedPeerCertificateChain());
        EXPECT_EQ(cert_chain, server_connection->ssl()->urlEncodedPemEncodedPeerCertificateChain());

        // Assert twice to ensure a cached value is returned and still valid.
        absl::Span<const std::string> pem_chain =
            server_connection->ssl()->pemEncodedPeerCertificateChain();
        std::string concatenated_chain = absl::StrJoin(pem_chain, "");
        EXPECT_EQ(options.expectedPeerCertChain(), concatenated_chain);
        pem_chain = server_connection->ssl()->pemEncodedPeerCertificateChain();
        concatenated_chain = absl::StrJoin(pem_chain, "");
        EXPECT_EQ(options.expectedPeerCertChain(), concatenated_chain);
      }
      if (!options.expectedValidatedPeerCertChain().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        absl::Span<const std::string> validated_chain =
            server_connection->ssl()->pemEncodedValidatedPeerCertificateChain();
        EXPECT_EQ(options.expectedValidatedPeerCertChain(), absl::StrJoin(validated_chain, ""));
        validated_chain = server_connection->ssl()->pemEncodedValidatedPeerCertificateChain();
        EXPECT_EQ(options.expectedValidatedPeerCertChain(), absl::StrJoin(validated_chain, ""));
      }
      if (!options.expectedValidFromTimePeerCert().empty()) {
        const std::string formatted = TestUtility::formatTime(
            server_connection->ssl()->validFromPeerCertificate().value(), "%b %e %H:%M:%S %Y GMT");
        EXPECT_EQ(options.expectedValidFromTimePeerCert(), formatted);
      }
      if (!options.expectedExpirationTimePeerCert().empty()) {
        const std::string formatted = TestUtility::formatTime(
            server_connection->ssl()->expirationPeerCertificate().value(), "%b %e %H:%M:%S %Y GMT");
        EXPECT_EQ(options.expectedExpirationTimePeerCert(), formatted);
      }
      if (options.expectNoCert()) {
        EXPECT_FALSE(server_connection->ssl()->peerCertificatePresented());
        EXPECT_FALSE(server_connection->ssl()->validFromPeerCertificate().has_value());
        EXPECT_FALSE(server_connection->ssl()->expirationPeerCertificate().has_value());
        EXPECT_EQ(EMPTY_STRING, server_connection->ssl()->sha256PeerCertificateDigest());
        EXPECT_EQ(EMPTY_STRING, server_connection->ssl()->sha1PeerCertificateDigest());
        EXPECT_EQ(EMPTY_STRING, server_connection->ssl()->urlEncodedPemEncodedPeerCertificate());
        EXPECT_EQ(EMPTY_STRING, server_connection->ssl()->pemEncodedPeerCertificate());
        EXPECT_EQ(EMPTY_STRING, server_connection->ssl()->subjectPeerCertificate());
        EXPECT_EQ(std::nullopt, server_connection->ssl()->parsedSubjectPeerCertificate());
        EXPECT_EQ(std::vector<std::string>{}, server_connection->ssl()->dnsSansPeerCertificate());
        EXPECT_EQ(std::vector<std::string>{}, server_connection->ssl()->ipSansPeerCertificate());
        EXPECT_EQ(std::vector<std::string>{}, server_connection->ssl()->emailSansPeerCertificate());
        EXPECT_EQ(std::vector<std::string>{},
                  server_connection->ssl()->othernameSansPeerCertificate());
        EXPECT_EQ(std::vector<std::string>{}, server_connection->ssl()->oidsPeerCertificate());
      }
      if (options.expectNoCertChain()) {
        EXPECT_EQ(EMPTY_STRING,
                  server_connection->ssl()->urlEncodedPemEncodedPeerCertificateChain());
        EXPECT_TRUE(server_connection->ssl()->pemEncodedPeerCertificateChain().empty());
        EXPECT_TRUE(server_connection->ssl()->pemEncodedValidatedPeerCertificateChain().empty());
      }
      if (!options.expectedSni().empty()) {
        EXPECT_EQ(options.expectedSni(), server_connection->ssl()->sni());
      }

      const SslHandshakerImpl* ssl_socket =
          dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
      SSL* client_ssl_socket = ssl_socket->ssl();
      const uint8_t* response_head;
      size_t response_len;
      SSL_get0_ocsp_response(client_ssl_socket, &response_head, &response_len);
      std::string ocsp_response{reinterpret_cast<const char*>(response_head), response_len};
      EXPECT_EQ(options.expectedOcspResponse(), ocsp_response);

      // By default, the session is not created with session resumption. With TLS 1.2, the client
      // sees a session ID but the server doesn't. TLS 1.3 has no session ID on the client. A
      // TLS 1.3 server has no session ID with BoringSSL, but OpenSSL creates one when it sends a
      // ticket.
      if (client_connection->ssl()->tlsVersion() == "TLSv1.3") {
        EXPECT_EQ(EMPTY_STRING, client_connection->ssl()->sessionId());
        EXPECT_EQ(SSL_SELECT(true, false), server_connection->ssl()->sessionId().empty());
      } else {
        EXPECT_EQ(EMPTY_STRING, server_connection->ssl()->sessionId());
        EXPECT_NE(EMPTY_STRING, client_connection->ssl()->sessionId());
      }

      server_connection->close(Network::ConnectionCloseType::NoFlush);
      client_connection->close(Network::ConnectionCloseType::NoFlush);
      dispatcher->exit();
    }
  };

  size_t close_count = 0;
  auto close_second_time = [&close_count, &dispatcher]() {
    if (++close_count == 2) {
      dispatcher->exit();
    }
  };

  if (options.expectSuccess()) {
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  } else {
    if (options.expectClientConnectedBeforeFailure()) {
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
    }
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { close_second_time(); });
    EXPECT_CALL(server_connection_callbacks, onEvent(options.expectedServerCloseEvent()))
        .WillOnce([&](Network::ConnectionEvent) -> void { close_second_time(); });
  }

  if (options.expectedVerifyErrorCode() != -1) {
    EXPECT_LOG_CONTAINS("debug", X509_verify_cert_error_string(options.expectedVerifyErrorCode()),
                        dispatcher->run(Event::Dispatcher::RunType::Block));
  } else {
    dispatcher->run(Event::Dispatcher::RunType::Block);
  }

  if (!options.expectedServerStats().empty()) {
    EXPECT_EQ(1UL, server_stats_store.counter(options.expectedServerStats()).value());
  }

  if (!options.notExpectedServerStats().empty()) {
    EXPECT_EQ(0, server_stats_store.counter(options.notExpectedServerStats()).value());
  }

  if (!options.notExpectedClientStats().empty()) {
    EXPECT_EQ(0, client_stats_store.counter(options.notExpectedClientStats()).value());
  }

  if (options.expectSuccess()) {
    EXPECT_EQ("", client_connection->transportFailureReason());
    EXPECT_EQ("", server_connection->transportFailureReason());
  } else {
    EXPECT_THAT(std::string(client_connection->transportFailureReason()),
                ContainsRegex(options.expectedTransportFailureReasonContains()));
    EXPECT_NE("", server_connection->transportFailureReason());
  }
}

// Runs testUtil() for a server that rejects the client certificate, once with TLS 1.2 and once with
// TLS 1.3. With TLS 1.3, the client completes its handshake before the server validates the client
// certificate, so the client sees Connected before the server closes the connection.
void testUtilClientCertRejected(TestUtilOptions& options) {
  testUtil(options.setClientTlsVersion(TlsParameters::TLSv1_2));
  testUtil(options.setClientTlsVersion(TlsParameters::TLSv1_3));
}

/**
 * A class to hold the options for testUtilV2().
 */
class TestUtilOptionsV2 : public TestUtilOptionsBase {
public:
  TestUtilOptionsV2(
      const envoy::config::listener::v3::Listener& listener,
      const envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext& client_ctx_proto,
      bool expect_success, Network::Address::IpVersion version,
      bool skip_server_failure_reason_check = false)
      : TestUtilOptionsBase(expect_success, version),
        skip_server_failure_reason_check_(skip_server_failure_reason_check), listener_(listener),
        client_ctx_proto_(client_ctx_proto), transport_socket_options_(nullptr) {
    if (expect_success) {
      setExpectedServerStats("ssl.handshake").setExpectedClientStats("ssl.handshake");
    } else {
      setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedClientStats("ssl.connection_error");
    }
  }

  bool skipServerFailureReasonCheck() const { return skip_server_failure_reason_check_; }
  const envoy::config::listener::v3::Listener& listener() const { return listener_; }
  const envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext& clientCtxProto() const {
    return client_ctx_proto_;
  }
  const std::string& expectedClientStats() const { return expected_client_stats_; }

  TestUtilOptionsV2& setExpectedServerStats(const std::string& expected_server_stats) {
    TestUtilOptionsBase::setExpectedServerStats(expected_server_stats);
    return *this;
  }

  TestUtilOptionsV2& setExpectedClientCertUri(const std::string& expected_client_cert_uri) {
    TestUtilOptionsBase::setExpectedClientCertUri(expected_client_cert_uri);
    return *this;
  }

  TestUtilOptionsV2&
  setExpectedClientCertIpSans(const std::vector<std::string>& expected_client_cert_ips) {
    TestUtilOptionsBase::setExpectedClientIpSans(expected_client_cert_ips);
    return *this;
  }

  TestUtilOptionsV2&
  setExpectedClientCertEmailSans(const std::vector<std::string>& expected_client_cert_emails) {
    TestUtilOptionsBase::setExpectedClientEmailSans(expected_client_cert_emails);
    return *this;
  }

  TestUtilOptionsV2& setExpectedClientCertOthernameSans(
      const std::vector<std::string>& expected_client_cert_othernames) {
    TestUtilOptionsBase::setExpectedClientOthernameSans(expected_client_cert_othernames);
    return *this;
  }

  TestUtilOptionsV2& setExpectedClientStats(const std::string& expected_client_stats) {
    expected_client_stats_ = expected_client_stats;
    return *this;
  }

  // On both the server and the client, the counters whose names start with `stat_prefix` sum to
  // `expected_sum`, so a counter with an unexpected name under the prefix is caught too.
  TestUtilOptionsV2& setExpectedStatPrefixSum(const std::string& stat_prefix,
                                              uint64_t expected_sum) {
    expected_stat_prefix_ = stat_prefix;
    expected_stat_prefix_sum_ = expected_sum;
    return *this;
  }
  const std::string& expectedStatPrefix() const { return expected_stat_prefix_; }
  uint64_t expectedStatPrefixSum() const { return expected_stat_prefix_sum_; }

  TestUtilOptionsV2& setClientSession(const std::string& client_session) {
    client_session_ = client_session;
    return *this;
  }

  const std::string& clientSession() const { return client_session_; }

  TestUtilOptionsV2& setExpectedProtocolVersion(const std::string& expected_protocol_version) {
    expected_protocol_version_ = expected_protocol_version;
    return *this;
  }

  const std::string& expectedProtocolVersion() const { return expected_protocol_version_; }

  TestUtilOptionsV2& setExpectedCiphersuite(const std::string& expected_cipher_suite) {
    expected_cipher_suite_ = expected_cipher_suite;
    return *this;
  }

  const std::string& expectedCiphersuite() const { return expected_cipher_suite_; }

  TestUtilOptionsV2& setExpectedTlsGroup(const std::string& expected_tls_group) {
    expected_tls_group_ = expected_tls_group;
    return *this;
  }

  const std::string& expectedTlsGroup() const { return expected_tls_group_; }

  TestUtilOptionsV2& setExpectedServerCertDigest(const std::string& expected_server_cert_digest) {
    expected_server_cert_digest_ = expected_server_cert_digest;
    return *this;
  }

  const std::string& expectedServerCertDigest() const { return expected_server_cert_digest_; }

  TestUtilOptionsV2&
  setExpectedRequestedServerName(const std::string& expected_requested_server_name) {
    expected_requested_server_name_ = expected_requested_server_name;
    return *this;
  }

  const std::string& expectedRequestedServerName() const { return expected_requested_server_name_; }

  TestUtilOptionsV2& setExpectedALPNProtocol(const std::string& expected_alpn_protocol) {
    expected_alpn_protocol_ = expected_alpn_protocol;
    return *this;
  }

  const std::string& expectedALPNProtocol() const { return expected_alpn_protocol_; }

  TestUtilOptionsV2& setTransportSocketOptions(
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options) {
    transport_socket_options_ = transport_socket_options;
    return *this;
  }

  Network::TransportSocketOptionsConstSharedPtr transportSocketOptions() const {
    return transport_socket_options_;
  }

  TestUtilOptionsV2& setExpectedTransportFailureReasonContains(
      const std::string& expected_transport_failure_reason_contains) {
    expected_transport_failure_reason_contains_ = expected_transport_failure_reason_contains;
#ifdef ENVOY_SSL_OPENSSL
    if (expected_transport_failure_reason_contains_ == "TLSV1.*_BAD_CERTIFICATE_HASH_VALUE") {
      expected_transport_failure_reason_contains_ = "ssl/tls alert handshake failure";
    }
#endif
    return *this;
  }

  const std::string& expectedTransportFailureReasonContains() const {
    if (clientTlsVersion() == TlsParameters::TLSv1_3 &&
        !expected_tls13_transport_failure_reason_contains_.empty()) {
      return expected_tls13_transport_failure_reason_contains_;
    }
    return expected_transport_failure_reason_contains_;
  }

  // Overrides setExpectedTransportFailureReasonContains() when the client is limited to TLS 1.3,
  // for failures where the server sends a different alert with TLS 1.3.
  TestUtilOptionsV2& setExpectedTls13TransportFailureReasonContains(
      const std::string& expected_transport_failure_reason_contains) {
    expected_tls13_transport_failure_reason_contains_ = expected_transport_failure_reason_contains;
    return *this;
  }

  TestUtilOptionsV2& setClientTlsVersion(TlsParameters::TlsProtocol tls_version) {
    TestUtilOptionsBase::setClientTlsVersion(tls_version);
    return *this;
  }

private:
  bool skip_server_failure_reason_check_;
  const envoy::config::listener::v3::Listener& listener_;
  const envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext& client_ctx_proto_;
  std::string expected_client_stats_;
  std::string expected_stat_prefix_;
  uint64_t expected_stat_prefix_sum_{};

  std::string client_session_;
  std::string expected_cipher_suite_;
  std::string expected_tls_group_;
  std::string expected_protocol_version_;
  std::string expected_server_cert_digest_;
  std::string expected_requested_server_name_;
  std::string expected_alpn_protocol_;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options_;
  std::string expected_transport_failure_reason_contains_;
  std::string expected_tls13_transport_failure_reason_contains_;
};

void testUtilV2(const TestUtilOptionsV2& options) {
  Event::SimulatedTimeSystem time_system;
  NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);

  // SNI-based selection logic isn't happening in SslSocket anymore.
  ASSERT(options.listener().filter_chains().size() == 1);
  const auto& filter_chain = options.listener().filter_chains(0);
  std::vector<std::string> server_names(filter_chain.filter_chain_match().server_names().begin(),
                                        filter_chain.filter_chain_match().server_names().end());
  Stats::TestUtil::TestStore server_stats_store;
  Api::ApiPtr server_api = Api::createApiForTest(server_stats_store, time_system);
  NiceMock<Runtime::MockLoader> runtime;
  ON_CALL(transport_socket_factory_context.server_context_, api())
      .WillByDefault(ReturnRef(*server_api));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  const envoy::config::core::v3::TransportSocket& transport_socket =
      filter_chain.transport_socket();
  ASSERT(transport_socket.has_typed_config());
  std::ignore = transport_socket.typed_config().UnpackTo(&tls_context);

  auto server_cfg = *ServerContextConfigImpl::create(tls_context, transport_socket_factory_context,
                                                     server_names, false);

  auto factory_or_error = ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                         *server_stats_store.rootScope());
  THROW_IF_NOT_OK_REF(factory_or_error.status());
  auto server_ssl_socket_factory = std::move(*factory_or_error);

  Event::DispatcherPtr dispatcher(server_api->allocateDispatcher("test_thread"));
  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(options.version()));
  NiceMock<Network::MockTcpListenerCallbacks> callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      createListener(socket, callbacks, runtime, listener_config, overload_state,
                     server_api->randomGenerator(), *dispatcher);

  Stats::TestUtil::TestStore client_stats_store;
  Api::ApiPtr client_api = Api::createApiForTest(client_stats_store, time_system);
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*client_api));

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context =
      options.clientCtxProto();
  applyClientTlsVersion(options, client_tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
  auto client_factory_or_error = ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                *client_stats_store.rootScope());
  THROW_IF_NOT_OK_REF(client_factory_or_error.status());
  auto client_ssl_socket_factory = std::move(*client_factory_or_error);
  Network::ClientConnectionPtr client_connection = dispatcher->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(options.transportSocketOptions(), nullptr),
      nullptr, nullptr);

  if (!options.clientSession().empty()) {
    const SslHandshakerImpl* ssl_socket =
        dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
    SSL* client_ssl_socket = ssl_socket->ssl();
    SSL_CTX* client_ssl_context = SSL_get_SSL_CTX(client_ssl_socket);
    SSL_SESSION* client_ssl_session =
        SSL_SESSION_from_bytes(reinterpret_cast<const uint8_t*>(options.clientSession().data()),
                               options.clientSession().size(), client_ssl_context);
    int rc = SSL_set_session(client_ssl_socket, client_ssl_session);
    ASSERT(rc == 1);
    SSL_SESSION_free(client_ssl_session);
  }

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    std::string sni = options.transportSocketOptions() != nullptr &&
                              options.transportSocketOptions()->serverNameOverride().has_value()
                          ? options.transportSocketOptions()->serverNameOverride().value()
                          : options.clientCtxProto().sni();
    socket->setRequestedServerName(sni);
    Network::TransportSocketPtr transport_socket =
        server_ssl_socket_factory->createDownstreamTransportSocket();
    EXPECT_FALSE(transport_socket->startSecureTransport());
    server_connection = dispatcher->createServerConnection(
        std::move(socket), std::move(transport_socket), stream_info);
    server_connection->addConnectionCallbacks(server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  size_t connect_count = 0;
  auto connect_second_time = [&]() {
    if (++connect_count == 2) {
      if (!options.expectedServerCertDigest().empty()) {
        EXPECT_EQ(options.expectedServerCertDigest(),
                  client_connection->ssl()->sha256PeerCertificateDigest());
      }
      if (!options.expectedALPNProtocol().empty()) {
        EXPECT_EQ(options.expectedALPNProtocol(), client_connection->nextProtocol());
      }
      // Assert twice to ensure a cached value is returned and still valid.
      EXPECT_EQ(options.expectedClientCertUri(), server_connection->ssl()->uriSanPeerCertificate());
      EXPECT_EQ(options.expectedClientCertUri(), server_connection->ssl()->uriSanPeerCertificate());
      EXPECT_EQ(options.expectedClientCertIpSans(),
                server_connection->ssl()->ipSansPeerCertificate());
      // Assert twice to ensure a cached value is returned and still valid.
      EXPECT_EQ(options.expectedClientCertIpSans(),
                server_connection->ssl()->ipSansPeerCertificate());
      EXPECT_EQ(options.expectedClientCertEmailSans(),
                server_connection->ssl()->emailSansPeerCertificate());
      // Assert twice to ensure a cached value is returned and still valid.
      EXPECT_EQ(options.expectedClientCertEmailSans(),
                server_connection->ssl()->emailSansPeerCertificate());
      EXPECT_EQ(options.expectedClientCertOthernameSans(),
                server_connection->ssl()->othernameSansPeerCertificate());
      // Assert twice to ensure a cached value is returned and still valid.
      EXPECT_EQ(options.expectedClientCertOthernameSans(),
                server_connection->ssl()->othernameSansPeerCertificate());
      const SslHandshakerImpl* ssl_socket =
          dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
      SSL* client_ssl_socket = ssl_socket->ssl();
      if (!options.expectedProtocolVersion().empty()) {
        // Assert twice to ensure a cached value is returned and still valid.
        EXPECT_EQ(options.expectedProtocolVersion(), client_connection->ssl()->tlsVersion());
        EXPECT_EQ(options.expectedProtocolVersion(), client_connection->ssl()->tlsVersion());
      }
      if (!options.expectedCiphersuite().empty()) {
        EXPECT_EQ(options.expectedCiphersuite(), client_connection->ssl()->ciphersuiteString());
        const SSL_CIPHER* cipher =
            SSL_get_cipher_by_value(client_connection->ssl()->ciphersuiteId());
        EXPECT_NE(nullptr, cipher);
        EXPECT_EQ(options.expectedCiphersuite(), SSL_CIPHER_get_name(cipher));
      }
      if (!options.expectedTlsGroup().empty()) {
        EXPECT_EQ(options.expectedTlsGroup(), client_connection->ssl()->tlsGroupString());
        uint16_t group_id = client_connection->ssl()->tlsGroupId();
        EXPECT_NE(0, group_id);
        const char* group_name = SSL_get_group_name(group_id);
        EXPECT_NE(nullptr, group_name);
        EXPECT_EQ(options.expectedTlsGroup(), group_name);
      }

      std::optional<std::string> server_ssl_requested_server_name;
      const SslHandshakerImpl* server_ssl_socket =
          dynamic_cast<const SslHandshakerImpl*>(server_connection->ssl().get());
      SSL* server_ssl = server_ssl_socket->ssl();
      auto requested_server_name = SSL_get_servername(server_ssl, TLSEXT_NAMETYPE_host_name);
      if (requested_server_name != nullptr) {
        server_ssl_requested_server_name = std::string(requested_server_name);
      }

      if (!options.expectedRequestedServerName().empty()) {
        EXPECT_TRUE(server_ssl_requested_server_name.has_value());
        EXPECT_EQ(options.expectedRequestedServerName(), server_ssl_requested_server_name.value());
      } else {
        EXPECT_FALSE(server_ssl_requested_server_name.has_value());
      }

      const uint16_t tls_version = SSL_version(client_ssl_socket);
      if (SSL3_VERSION <= tls_version && tls_version <= TLS1_2_VERSION) {
        // Prior to TLS 1.3, one should be able to resume the session. With TLS
        // 1.3, tickets come after the handshake and the SSL_SESSION on the
        // client is a dummy object.
        SSL_SESSION* client_ssl_session = SSL_get_session(client_ssl_socket);
        EXPECT_TRUE(SSL_SESSION_is_resumable(client_ssl_session));
      }
      server_connection->close(Network::ConnectionCloseType::NoFlush);
      client_connection->close(Network::ConnectionCloseType::NoFlush);
      dispatcher->exit();
    }
  };

  size_t close_count = 0;
  auto close_second_time = [&close_count, &dispatcher]() {
    if (++close_count == 2) {
      dispatcher->exit();
    }
  };

  if (options.expectSuccess()) {
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void {
          EXPECT_EQ(options.expectedRequestedServerName(),
                    server_connection->requestedServerName());
          connect_second_time();
        });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  } else {
    if (options.expectClientConnectedBeforeFailure()) {
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
    }
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { close_second_time(); });
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { close_second_time(); });
  }

  dispatcher->run(Event::Dispatcher::RunType::Block);

  if (!options.expectedServerStats().empty()) {
    EXPECT_EQ(1UL, server_stats_store.counter(options.expectedServerStats()).value())
        << options.expectedServerStats();
  }

  if (!options.expectedClientStats().empty()) {
    // When the client's handshake completes before the server rejects it, closing the socket calls
    // SSL_shutdown(). OpenSSL fails that call after the fatal alert, counting a second error.
    const uint64_t expected_client_count =
        !options.expectSuccess() && options.expectClientConnectedBeforeFailure()
            ? SSL_SELECT(1UL, 2UL)
            : 1UL;
    EXPECT_EQ(expected_client_count,
              client_stats_store.counter(options.expectedClientStats()).value());
  }

  if (!options.expectedStatPrefix().empty()) {
    for (Stats::TestUtil::TestStore* store : {&server_stats_store, &client_stats_store}) {
      uint64_t sum = 0;
      for (const Stats::CounterSharedPtr& counter : store->counters()) {
        if (absl::StartsWith(counter->name(), options.expectedStatPrefix())) {
          sum += counter->value();
        }
      }
      EXPECT_EQ(options.expectedStatPrefixSum(), sum) << options.expectedStatPrefix();
    }
  }

  if (options.expectSuccess()) {
    EXPECT_EQ("", client_connection->transportFailureReason());
    EXPECT_EQ("", server_connection->transportFailureReason());
  } else {
    EXPECT_THAT(std::string(client_connection->transportFailureReason()),
                ContainsRegex(options.expectedTransportFailureReasonContains()));
    if (!options.skipServerFailureReasonCheck()) {
      EXPECT_NE("", server_connection->transportFailureReason());
    }
  }
}

// Runs testUtilV2() for a server that rejects the client certificate, once with TLS 1.2 and once
// with TLS 1.3. With TLS 1.3, the client completes its handshake before the server validates the
// client certificate, so the client sees Connected before the server closes the connection.
void testUtilV2ClientCertRejected(TestUtilOptionsV2& options) {
  testUtilV2(options.setClientTlsVersion(TlsParameters::TLSv1_2));
  testUtilV2(options.setClientTlsVersion(TlsParameters::TLSv1_3));
}

void updateFilterChain(
    const envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext& tls_context,
    envoy::config::listener::v3::FilterChain& filter_chain) {
  std::ignore =
      filter_chain.mutable_transport_socket()->mutable_typed_config()->PackFrom(tls_context);
}

struct OptionalServerConfig {
  std::optional<std::string> cert_hash;
  std::optional<std::string> trusted_ca;
  std::optional<bool> allow_expired_cert;
};

void configureServerAndExpiredClientCertificate(
    envoy::config::listener::v3::Listener& listener,
    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext& client,
    const OptionalServerConfig& server_config) {
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"));

  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  if (server_config.trusted_ca.has_value()) {
    server_validation_ctx->mutable_trusted_ca()->set_filename(
        TestEnvironment::substitute(server_config.trusted_ca.value()));
  } else {
    server_validation_ctx->mutable_trusted_ca()->set_filename(
        TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  }
  if (server_config.allow_expired_cert.has_value()) {
    server_validation_ctx->set_allow_expired_certificate(server_config.allow_expired_cert.value());
  }
  if (server_config.cert_hash.has_value()) {
    server_validation_ctx->add_verify_certificate_hash(server_config.cert_hash.value());
  }
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/expired_san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/expired_san_uri_key.pem"));
}

TestUtilOptionsV2 createProtocolTestOptions(
    const envoy::config::listener::v3::Listener& listener,
    const envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext& client_ctx,
    Network::Address::IpVersion version, std::string protocol) {
  std::string stats = "ssl.versions." + protocol;
  TestUtilOptionsV2 options(listener, client_ctx, true, version);
  options.setExpectedServerStats(stats).setExpectedClientStats(stats);
  return options.setExpectedProtocolVersion(protocol);
}

} // namespace

class SslSocketTest : public SslCertsTest,
                      public testing::WithParamInterface<Network::Address::IpVersion> {
protected:
  SslSocketTest()
      : dispatcher_(api_->allocateDispatcher("test_thread")),
        stream_info_(api_->timeSource(), nullptr, StreamInfo::FilterState::LifeSpan::Connection),
        version_(GetParam()) {}

  void testClientSessionResumption(const std::string& server_ctx_yaml,
                                   const std::string& client_ctx_yaml, bool expect_reuse,
                                   const Network::Address::IpVersion version);
  void testClientSessionResumptionSniSequence(const std::string& server_ctx_yaml,
                                              const std::string& client_ctx_yaml,
                                              const std::vector<uint64_t>& expected_reuse_counts,
                                              const Network::Address::IpVersion version);
  void testClientSessionResumptionEndpointSequence(const std::string& server_a_ctx_yaml,
                                                   const std::string& server_b_ctx_yaml,
                                                   const std::string& client_ctx_yaml,
                                                   bool expect_cross_endpoint_reuse,
                                                   const Network::Address::IpVersion version);

  Network::ListenerPtr createListener(Network::SocketSharedPtr&& socket,
                                      Network::TcpListenerCallbacks& cb, Runtime::Loader& runtime,
                                      const Network::ListenerConfig& listener_config,
                                      Server::ThreadLocalOverloadStateOptRef overload_state,
                                      Event::Dispatcher& dispatcher) {
    return std::make_unique<Network::TcpListenerImpl>(
        dispatcher, api_->randomGenerator(), runtime, std::move(socket), cb,
        listener_config.bindToPort(), listener_config.ignoreGlobalConnLimit(),
        listener_config.shouldBypassOverloadManager(),
        listener_config.maxConnectionsToAcceptPerSocketEvent(), overload_state);
  }

  NiceMock<Runtime::MockLoader> runtime_;
  Event::DispatcherPtr dispatcher_;
  StreamInfo::StreamInfoImpl stream_info_;
  Network::Address::IpVersion version_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, SslSocketTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Address constructors throw when the host does not support the address family, so each IP
// version instance of a test uses addresses of only its own family.
std::string sessionCacheEndpoint(Network::Address::IpVersion version, size_t index,
                                 uint32_t port = 9000) {
  return version == Network::Address::IpVersion::v4
             ? absl::StrCat("10.0.0.", index, ":", port)
             : absl::StrCat("[2001:db8::", absl::Hex(index), "]:", port);
}

class ClientSessionCacheTestContext {
public:
  // Builds the real client TLS context/factory used by ClientContextImpl while
  // letting direct cache tests avoid setting up a full client/server handshake.
  explicit ClientSessionCacheTestContext(const std::string& client_ctx_yaml)
      : manager_(server_factory_context_) {
    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx_proto;
    TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_ctx_proto);

    auto client_cfg =
        *ClientContextConfigImpl::create(client_ctx_proto, transport_socket_factory_context_);
    client_ssl_socket_factory_ = *ClientSslSocketFactory::create(std::move(client_cfg), manager_,
                                                                 *client_stats_store_.rootScope());
    client_context_ = ClientContextImplPeer::getClientContextImpl(*client_ssl_socket_factory_);
  }

  ClientContextImpl& clientContext() {
    RELEASE_ASSERT(client_context_ != nullptr, "");
    return *client_context_;
  }

  static Upstream::HostDescriptionConstSharedPtr hostAt(absl::string_view address) {
    auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
    host->address_ = *Network::Utility::resolveUrl(absl::StrCat("tcp://", address));
    ON_CALL(*host, address()).WillByDefault(Return(host->address_));
    return host;
  }

  bssl::UniquePtr<SSL> newSsl(Upstream::HostDescriptionConstSharedPtr host,
                              Network::TransportSocketOptionsConstSharedPtr options = nullptr) {
    auto ssl_or_error = clientContext().newSsl(options, std::move(host));
    RELEASE_ASSERT(ssl_or_error.ok(), ssl_or_error.status().ToString());
    return std::move(ssl_or_error.value());
  }

  // Returns the session that the cache installs on a new connection to host, or nullptr. The
  // caller owns a reference, so the pointer stays valid after the cache drops a single-use entry.
  bssl::UniquePtr<SSL_SESSION>
  sessionOffered(Upstream::HostDescriptionConstSharedPtr host,
                 Network::TransportSocketOptionsConstSharedPtr options = nullptr) {
    return retain(SSL_get_session(newSsl(std::move(host), std::move(options)).get()));
  }

  // Delivers a new session on an open connection, as BoringSSL does when a ticket arrives, and
  // returns a reference to it so tests can compare later cache selections against it.
  bssl::UniquePtr<SSL_SESSION> deliverSession(SSL* ssl,
                                              uint16_t protocol_version = TLS1_2_VERSION) {
    SSL_SESSION* session = ClientContextImplPeer::newSession(ssl, protocol_version);
    bssl::UniquePtr<SSL_SESSION> delivered = retain(session);
    RELEASE_ASSERT(ClientContextImplPeer::newSessionKey(clientContext(), ssl, session) == 1, "");
    return delivered;
  }

  // Opens a new connection to host and delivers one session on it. Opening the connection first
  // takes a cached session, exactly as a real handshake would.
  bssl::UniquePtr<SSL_SESSION>
  learnSession(Upstream::HostDescriptionConstSharedPtr host,
               Network::TransportSocketOptionsConstSharedPtr options = nullptr) {
    return deliverSession(newSsl(std::move(host), std::move(options)).get());
  }

private:
  static bssl::UniquePtr<SSL_SESSION> retain(SSL_SESSION* session) {
    if (session != nullptr) {
      SSL_SESSION_up_ref(session);
    }
    return bssl::UniquePtr<SSL_SESSION>(session);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  ContextManagerImpl manager_;
  Stats::TestUtil::TestStore client_stats_store_;
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context_;
  std::unique_ptr<ClientSslSocketFactory> client_ssl_socket_factory_;
  std::shared_ptr<ClientContextImpl> client_context_;
};

TEST_P(SslSocketTest, ServerTransportSocketOptions) {
  Stats::TestUtil::TestStore server_stats_store;
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";
  ;
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), tls_context);
  auto server_cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  auto server_ssl_socket_factory = ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                  *server_stats_store.rootScope())
                                       .value();
  auto ssl_socket = server_ssl_socket_factory->createDownstreamTransportSocket();
  auto ssl_handshaker = dynamic_cast<const SslHandshakerImpl*>(ssl_socket->ssl().get());
  auto shared_ptr_ptr = static_cast<const Network::TransportSocketOptionsConstSharedPtr*>(
      SSL_get_app_data(ssl_handshaker->ssl()));
  ASSERT_NE(nullptr, shared_ptr_ptr);
  EXPECT_EQ(nullptr, (*shared_ptr_ptr).get());
}

TEST_P(SslSocketTest, GetCertDigest) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSha256Digest(TEST_NO_SAN_CERT_256_HASH)
               .setExpectedSha1Digest(TEST_NO_SAN_CERT_1_HASH)
               .setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL));
}

TEST_P(SslSocketTest, GetCertDigestInvalidFiles) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(
      test_options.setExpectedSha256Digest("").setExpectedSha1Digest("").setExpectedSerialNumber(
          ""));
}

TEST_P(SslSocketTest, GetCertDigests) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  std::vector<std::string> sha256Digests = {TEST_NO_SAN_CERT_256_HASH,
                                            TEST_INTERMEDIATE_CA_CERT_256_HASH};
  std::vector<std::string> sha1Digests = {TEST_NO_SAN_CERT_1_HASH,
                                          TEST_INTERMEDIATE_CA_CERT_1_HASH};
  std::vector<std::string> serialNumbers = {TEST_NO_SAN_CERT_SERIAL,
                                            TEST_INTERMEDIATE_CA_CERT_SERIAL};
  testUtil(test_options.setExpectedSha256Digests(sha256Digests)
               .setExpectedSha1Digests(sha1Digests)
               .setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL) // test checks first serial #
               .setExpectedSerialNumbers(serialNumbers));
}

TEST_P(SslSocketTest, GetIssuerPeerCertificateDigest) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  require_client_certificate: true
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/intermediate_ca_cert_chain.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_SAN_DNS3_CERT_SERIAL)
               .setExpectedSha256PeerCertificateIssuerDigest(TEST_INTERMEDIATE_CA_CERT_256_HASH)
               .setExpectedSerialNumberPeerCertificateIssuer(TEST_INTERMEDIATE_CA_CERT_SERIAL));
}

// Verify that validatedPeerIssuer() returns the correct issuer when the client sends only a
// leaf certificate with no intermediate chain. BoringSSL's X509_verify_cert builds the validated
// chain using the trust store, so validated_chain_[1] is the CA that signed the leaf.
TEST_P(SslSocketTest, GetIssuerPeerCertificateDigestLeafOnly) {
  // no_san_cert.pem contains a single leaf cert signed directly by ca_cert.pem (Root CA).
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  require_client_certificate: true
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL)
               .setExpectedSha256PeerCertificateIssuerDigest(TEST_CA_CERT_256_HASH)
               .setExpectedSerialNumberPeerCertificateIssuer(TEST_CA_CERT_SERIAL));
}

// Verify that validatedPeerIssuer() returns the correct issuer even when the client sends a
// chain containing a decoy CA that did not sign the leaf. BoringSSL's X509_verify_cert re-orders
// the chain correctly, so validated_chain_[1] is the actual issuer (Intermediate CA), not the
// decoy (Root CA).
//
// Client sends: leaf (san_dns3) + Root CA (decoy) + Intermediate CA (actual issuer).
// After validation: validated_chain_ = [leaf, Intermediate CA, Root CA].
TEST_P(SslSocketTest, GetIssuerPeerCertificateDigestDecoyInChain) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_with_decoy_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  require_client_certificate: true
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/intermediate_ca_cert_chain.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_SAN_DNS3_CERT_SERIAL)
               .setExpectedSha256PeerCertificateIssuerDigest(TEST_INTERMEDIATE_CA_CERT_256_HASH)
               .setExpectedSerialNumberPeerCertificateIssuer(TEST_INTERMEDIATE_CA_CERT_SERIAL));
}

// Verify that sha256PeerCertificateIssuerDigest() and serialNumberPeerCertificateIssuer()
// return empty strings when mTLS is not configured (no client certificate).
TEST_P(SslSocketTest, GetIssuerPeerCertificateDigestNonMtls) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  require_client_certificate: false
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(
      test_options.setExpectNoCert().setExpectNoCertChain().setExpectEmptyPeerCertificateIssuer());
}

// Verify that sha256PeerCertificateIssuerDigest() and serialNumberPeerCertificateIssuer()
// return empty strings when the client certificate is not trusted (ACCEPT_UNTRUSTED).
// The validated chain is empty, so no issuer is available.
TEST_P(SslSocketTest, GetIssuerPeerCertificateDigestUntrusted) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  require_client_certificate: true
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"
      trust_chain_verification: ACCEPT_UNTRUSTED
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL)
               .setExpectEmptyPeerCertificateIssuer());
}

// Verify that sha256PeerCertificateIssuerDigest() and serialNumberPeerCertificateIssuer()
// return empty strings for a self-signed client certificate. The validated chain has only
// one entry (the self-signed cert itself), so there is no issuer certificate.
TEST_P(SslSocketTest, GetIssuerPeerCertificateDigestSelfSigned) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  require_client_certificate: true
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_SELFSIGNED_CERT_SERIAL)
               .setExpectEmptyPeerCertificateIssuer());
}

TEST_P(SslSocketTest, GetCertDigestsInvalidFiles) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  std::vector<std::string> emptyStringVec;
  testUtil(test_options.setExpectedSha256Digests(emptyStringVec)
               .setExpectedSha1Digests(emptyStringVec)
               .setExpectedSerialNumbers(emptyStringVec));
}

TEST_P(SslSocketTest, GetCertDigestInline) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  // From test/common/tls/test_data/san_dns_cert.pem.
  server_cert->mutable_certificate_chain()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem")));

  // From test/common/tls/test_data/san_dns_key.pem.
  server_cert->mutable_private_key()->set_inline_bytes(TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem")));

  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  // From test/common/tls/test_data/ca_certificates.pem.
  server_validation_ctx->mutable_trusted_ca()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(
          TestEnvironment::substitute("{{ test_rundir "
                                      "}}/test/common/tls/test_data/ca_certificates.pem")));

  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client_ctx.mutable_common_tls_context()->add_tls_certificates();

  // From test/common/tls/test_data/san_uri_cert.pem.
  client_cert->mutable_certificate_chain()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem")));

  // From test/common/tls/test_data/san_uri_key.pem.
  client_cert->mutable_private_key()->set_inline_bytes(TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem")));

  TestUtilOptionsV2 test_options(listener, client_ctx, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_SAN_DNS_CERT_256_HASH));
}

TEST_P(SslSocketTest, GetCertDigestInlineWithIpSanClientCerts) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  // From test/common/tls/test_data/san_dns_cert.pem.
  server_cert->mutable_certificate_chain()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem")));

  // From test/common/tls/test_data/san_dns_key.pem.
  server_cert->mutable_private_key()->set_inline_bytes(TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem")));

  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  // From test/common/tls/test_data/ca_certificates.pem.
  server_validation_ctx->mutable_trusted_ca()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(
          TestEnvironment::substitute("{{ test_rundir "
                                      "}}/test/common/tls/test_data/ca_certificates.pem")));

  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client_ctx.mutable_common_tls_context()->add_tls_certificates();

  // From test/common/tls/test_data/san_ip_cert.pem.
  client_cert->mutable_certificate_chain()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/san_ip_cert.pem")));

  // From test/common/tls/test_data/san_ip_key.pem.
  client_cert->mutable_private_key()->set_inline_bytes(TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_ip_key.pem")));

  TestUtilOptionsV2 test_options(listener, client_ctx, true, version_);
  testUtilV2(test_options.setExpectedClientCertIpSans({"1.1.1.1"})
                 .setExpectedServerCertDigest(TEST_SAN_DNS_CERT_256_HASH));
}

TEST_P(SslSocketTest, GetEmailAndOthernameSanClientCerts) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  server_cert->mutable_certificate_chain()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem")));

  server_cert->mutable_private_key()->set_inline_bytes(TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem")));

  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(
          TestEnvironment::substitute("{{ test_rundir "
                                      "}}/test/common/tls/test_data/ca_certificates.pem")));

  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client_ctx.mutable_common_tls_context()->add_tls_certificates();

  client_cert->mutable_certificate_chain()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/spiffe_san_cert.pem")));

  client_cert->mutable_private_key()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/spiffe_san_key.pem")));

  TestUtilOptionsV2 test_options(listener, client_ctx, true, version_);
  testUtilV2(test_options.setExpectedClientCertEmailSans({"envoy@example.com"})
                 .setExpectedClientCertUri("spiffe://example.com/workload"));

  client_cert->mutable_certificate_chain()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/san_othername_cert.pem")));

  client_cert->mutable_private_key()->set_inline_bytes(
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/san_othername_key.pem")));

  TestUtilOptionsV2 test_options2(listener, client_ctx, true, version_);
  testUtilV2(test_options2.setExpectedClientCertOthernameSans({"server1.example.com"}));
}

TEST_P(SslSocketTest, GetCertDigestServerCertWithIntermediateCA) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSha256Digest(TEST_NO_SAN_CERT_256_HASH)
               .setExpectedSha1Digest(TEST_NO_SAN_CERT_1_HASH)
               .setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL));
}

TEST_P(SslSocketTest, GetCertDigestServerCertWithoutCommonName) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_only_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_only_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSha256Digest(TEST_NO_SAN_CERT_256_HASH)
               .setExpectedSha1Digest(TEST_NO_SAN_CERT_1_HASH)
               .setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL));
}

TEST_P(SslSocketTest, GetUriWithUriSan) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      match_typed_subject_alt_names:
      - san_type: URI
        matcher:
          exact: "spiffe://lyft.com/test-team"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
               .setExpectedSerialNumber(TEST_SAN_URI_CERT_SERIAL));
}

// Verify that IP SANs work with an IPv4 address specified in the validation context.
TEST_P(SslSocketTest, Ipv4San) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/config/integration/certs/upstreamcacert.pem"
      match_typed_subject_alt_names:
      - san_type: IP_ADDRESS
        matcher:
          exact: "127.0.0.1"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/config/integration/certs/upstreamlocalhostcert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/config/integration/certs/upstreamlocalhostkey.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options);
}

// Verify that IP SANs work with an IPv6 address specified in the validation context.
TEST_P(SslSocketTest, Ipv6San) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/config/integration/certs/upstreamcacert.pem"
      match_typed_subject_alt_names:
      - san_type: IP_ADDRESS
        matcher:
          exact: "::1"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/config/integration/certs/upstreamlocalhostcert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/config/integration/certs/upstreamlocalhostkey.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options);
}

TEST_P(SslSocketTest, GetNoUriWithDnsSan) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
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

  // The SAN field only has DNS, expect "" for uriSanPeerCertificate().
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_SAN_DNS_CERT_SERIAL));
}

TEST_P(SslSocketTest, NoCert) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.no_certificate")
               .setExpectNoCert()
               .setExpectNoCertChain());
}

TEST_P(SslSocketTest, NoLocalCert) {
  ContextManagerImpl manager(factory_context_.serverFactoryContext());
  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Stats::TestUtil::TestStore client_stats_store;
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);

  EXPECT_EQ(std::vector<std::string>{}, client_connection->ssl()->uriSanLocalCertificate());
  EXPECT_EQ(std::vector<std::string>{}, client_connection->ssl()->dnsSansLocalCertificate());
  EXPECT_EQ(std::vector<std::string>{}, client_connection->ssl()->ipSansLocalCertificate());
  EXPECT_EQ(std::vector<std::string>{}, client_connection->ssl()->emailSansLocalCertificate());
  EXPECT_EQ(std::vector<std::string>{}, client_connection->ssl()->othernameSansLocalCertificate());
  EXPECT_EQ(std::vector<std::string>{}, client_connection->ssl()->oidsLocalCertificate());
  EXPECT_EQ(EMPTY_STRING, client_connection->ssl()->subjectLocalCertificate());

  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  client_connection->close(Network::ConnectionCloseType::NoFlush);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

// Prefer ECDSA certificate when multiple RSA certificates are present and the
// client is RSA/ECDSA capable. We validate TLSv1.2 only here, since we validate
// the e2e behavior on TLSv1.2/1.3 in ssl_integration_test.
TEST_P(SslSocketTest, MultiCertPreferEcdsaWithoutSni) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH);

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options);
}

// ssl.local_sigalgs tells which of an RSA and an ECDSA certificate was served, also with TLS 1.3
// where the cipher suite does not.
TEST_P(SslSocketTest, MultiCertLocalSigalgs) {
  const std::string server_ctx_yaml = R"EOF(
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

  struct TestCase {
    std::string tls_params;
    std::string cert_hash;
    std::string expected_stat;
  };
  const std::vector<TestCase> test_cases = {
      {R"EOF(
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256)EOF",
       TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH, "ssl.local_sigalgs.ecdsa_secp256r1_sha256"},
      {R"EOF(
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256)EOF",
       TEST_SELFSIGNED_CERT_256_HASH, "ssl.local_sigalgs.rsa_pss_rsae_sha256"},
      {R"EOF(
        tls_minimum_protocol_version: TLSv1_3
        tls_maximum_protocol_version: TLSv1_3)EOF",
       TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH, "ssl.local_sigalgs.ecdsa_secp256r1_sha256"},
      {R"EOF(
        tls_minimum_protocol_version: TLSv1_3
        tls_maximum_protocol_version: TLSv1_3
        signature_algorithms:
        - rsa_pss_rsae_sha256)EOF",
       TEST_SELFSIGNED_CERT_256_HASH, "ssl.local_sigalgs.rsa_pss_rsae_sha256"},
  };
  for (const auto& test_case : test_cases) {
    SCOPED_TRACE(test_case.tls_params);
    const std::string client_ctx_yaml =
        absl::StrCat("common_tls_context:\n  tls_params:", test_case.tls_params,
                     "\n  validation_context:\n    verify_certificate_hash: ", test_case.cert_hash);
    TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
    testUtil(test_options.setExpectedServerStats(test_case.expected_stat));
  }
}

// ssl.certificate.<cert_name>.selected tells which of an RSA and an ECDSA certificate was selected
// for a connection, also with TLS 1.3, where the cipher suite does not.
TEST_P(SslSocketTest, MultiCertSelectedStats) {
  // The certificates are inlined so that their generated names differ.
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  for (const auto& [cert, key] : std::vector<std::pair<std::string, std::string>>{
           {"selfsigned_cert.pem", "selfsigned_key.pem"},
           {"selfsigned_ecdsa_p256_cert.pem", "selfsigned_ecdsa_p256_key.pem"}}) {
    auto* tls_certificate = server_tls_context.mutable_common_tls_context()->add_tls_certificates();
    tls_certificate->mutable_certificate_chain()->set_inline_bytes(
        TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
            absl::StrCat("{{ test_rundir }}/test/common/tls/test_data/", cert))));
    tls_certificate->mutable_private_key()->set_filename(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/common/tls/test_data/", key)));
  }
  const std::string server_ctx_yaml = MessageUtil::getYamlStringFromMessage(server_tls_context);

  auto server_cfg =
      *ServerContextConfigImpl::create(server_tls_context, factory_context_, {}, false);
  const std::string rsa_stat = absl::StrCat(
      "ssl.certificate.", server_cfg->tlsCertificates()[0].get().certificateName(), ".selected");
  const std::string ecdsa_stat = absl::StrCat(
      "ssl.certificate.", server_cfg->tlsCertificates()[1].get().certificateName(), ".selected");
  ASSERT_NE(rsa_stat, ecdsa_stat);

  struct TestCase {
    std::string tls_params;
    std::string cert_hash;
    std::string expected_stat;
    std::string not_expected_stat;
  };
  const std::vector<TestCase> test_cases = {
      {R"EOF(
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256)EOF",
       TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH, ecdsa_stat, rsa_stat},
      {R"EOF(
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256)EOF",
       TEST_SELFSIGNED_CERT_256_HASH, rsa_stat, ecdsa_stat},
      {R"EOF(
        tls_minimum_protocol_version: TLSv1_3
        tls_maximum_protocol_version: TLSv1_3)EOF",
       TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH, ecdsa_stat, rsa_stat},
      {R"EOF(
        tls_minimum_protocol_version: TLSv1_3
        tls_maximum_protocol_version: TLSv1_3
        signature_algorithms:
        - rsa_pss_rsae_sha256)EOF",
       TEST_SELFSIGNED_CERT_256_HASH, rsa_stat, ecdsa_stat},
  };
  for (const auto& test_case : test_cases) {
    SCOPED_TRACE(test_case.tls_params);
    const std::string client_ctx_yaml =
        absl::StrCat("common_tls_context:\n  tls_params:", test_case.tls_params,
                     "\n  validation_context:\n    verify_certificate_hash: ", test_case.cert_hash);
    TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
    // Only the selected certificate counts the connection.
    testUtil(test_options.setExpectedServerStats(test_case.expected_stat)
                 .setNotExpectedServerStats(test_case.not_expected_stat));
  }
}

// The selection of a certificate is counted also when the handshake fails afterwards, here because
// the client presents no certificate.
TEST_P(SslSocketTest, CertificateSelectedStatsOnFailedHandshake) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"
      trust_chain_verification: VERIFY_TRUST_CHAIN
      verify_certificate_hash: "0000000000000000000000000000000000000000000000000000000000000000"
)EOF";
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      *ServerContextConfigImpl::create(server_tls_context, factory_context_, {}, false);

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats(absl::StrCat(
      "ssl.certificate.", server_cfg->tlsCertificates()[0].get().certificateName(), ".selected")));
}

// When client supports SNI, exact match is preferred over wildcard match.
TEST_P(SslSocketTest, MultiCertPreferExactSniMatch) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSni("server1.example.com"));
}

// When client supports SNI and multiple certs have a matching SAN, prefer the earlier
// cert in the list.
TEST_P(SslSocketTest, MultiCertPreferFirstCertWithSAN) {
  {
    const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                     TEST_SAN_DNS_RSA_1_CERT_256_HASH);
    const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_1_key.pem"
)EOF";

    TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
    testUtil(test_options.setExpectedSni("server1.example.com"));
  }

  // Now do the same test but with `tls_certificates` in the opposite order, and the client
  // validating the other certificate.
  {
    const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                     TEST_SAN_MULTIPLE_DNS_1_CERT_256_HASH);
    const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
)EOF";

    TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
    testUtil(test_options.setExpectedSni("server1.example.com"));
  }
}

// When client supports SNI and there is no exact match, validate that wildcard "*.example.com"
// matches to "wildcardonlymatch.example.com".
TEST_P(SslSocketTest, MultiCertWildcardSniMatch) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "wildcardonlymatch.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_MULTIPLE_DNS_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSni("wildcardonlymatch.example.com"));
}

// When client supports SNI and there is no exact match, validate that wildcard SAN *.example.com
// does not matches to a.wildcardonlymatch.example.com, so that the default/first cert is used.
TEST_P(SslSocketTest, MultiCertWildcardSniMismatch) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "a.wildcardonlymatch.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_NO_SAN_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  // The validation succeeds with default cert that does not match to SNI since Envoy does not
  // define the criteria that how to validate cert SAN based on SNI .
  testUtil(test_options.setExpectedSni("a.wildcardonlymatch.example.com"));
}

// On SNI match, the ECDSA certificate is preferred over RSA.
TEST_P(SslSocketTest, MultiCertPreferEcdsaOnSniMatch) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_ECDSA_1_CERT_256_HASH);

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_2_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_2_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSni("server1.example.com"));
}

namespace {

// Returns a client config that offers `tls_params` and accepts only the certificate with SHA-256
// hash `cert_hash`.
std::string keyPreferenceClientCtxYaml(absl::string_view sni, absl::string_view tls_params,
                                       absl::string_view cert_hash) {
  return absl::StrCat(sni.empty() ? "" : absl::StrCat("sni: \"", sni, "\"\n"),
                      "common_tls_context:\n  tls_params:", tls_params,
                      "\n  validation_context:\n    verify_certificate_hash: ", cert_hash);
}

// Returns a server config with the certificates <name>_cert.pem and the keys <name>_key.pem of
// `names`.
std::string keyPreferenceServerCtxYaml(const std::vector<std::string>& names) {
  std::string yaml = "common_tls_context:\n  tls_certificates:\n";
  for (const std::string& name : names) {
    absl::StrAppend(&yaml, "  - certificate_chain:\n      filename: \"{{ test_rundir }}",
                    "/test/common/tls/test_data/", name, "_cert.pem\"\n",
                    "    private_key:\n      filename: \"{{ test_rundir }}",
                    "/test/common/tls/test_data/", name, "_key.pem\"\n");
  }
  return yaml;
}

struct KeyPreferenceTestCase {
  std::string description;
  std::string tls_params;
  std::string expected_cert_hash;
  // Appended to the server config.
  std::string server_tls_params{};
};

// Certificates for server1.example.com, with the smaller keys of each type first, so that the
// preference does not depend on the order.
constexpr absl::string_view kServer1EcdsaAndRsaCerts = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_4096_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_rsa_4096_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_p384_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p384_key.pem"
)EOF";

constexpr absl::string_view kTls13WithP256AndP384 = R"EOF(
    tls_minimum_protocol_version: TLSv1_3
    tls_maximum_protocol_version: TLSv1_3
    signature_algorithms:
    - ecdsa_secp256r1_sha256
    - ecdsa_secp384r1_sha384
    - rsa_pss_rsae_sha256)EOF";

constexpr absl::string_view kTls13WithP256 = R"EOF(
    tls_minimum_protocol_version: TLSv1_3
    tls_maximum_protocol_version: TLSv1_3
    signature_algorithms:
    - ecdsa_secp256r1_sha256
    - rsa_pss_rsae_sha256)EOF";

constexpr absl::string_view kTls13WithRsaOnly = R"EOF(
    tls_minimum_protocol_version: TLSv1_3
    tls_maximum_protocol_version: TLSv1_3
    signature_algorithms:
    - rsa_pss_rsae_sha256)EOF";

} // namespace

// Of the certificates for a server name, a client gets the ECDSA one with the largest curve that it
// supports, if that is P-384 or larger, or else the RSA one with the largest key, if the client
// supports RSA.
TEST_P(SslSocketTest, MultiCertPreferStrongerKeys) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "true"}});
  const std::vector<KeyPreferenceTestCase> test_cases = {
      {"TLS 1.3 P-256 and P-384", std::string(kTls13WithP256AndP384),
       TEST_SAN_DNS_ECDSA_P384_1_CERT_256_HASH},
      // RSA 4096 is preferred over P-256, which is weaker.
      {"TLS 1.3 P-256", std::string(kTls13WithP256), TEST_SAN_DNS_RSA_4096_1_CERT_256_HASH},
      {"TLS 1.3 RSA", std::string(kTls13WithRsaOnly), TEST_SAN_DNS_RSA_4096_1_CERT_256_HASH},
      // TLS 1.3 does not use PKCS#1 v1.5 for handshake signatures with RSA keys.
      {"TLS 1.3 P-256 and RSA PKCS#1", R"EOF(
    tls_minimum_protocol_version: TLSv1_3
    tls_maximum_protocol_version: TLSv1_3
    signature_algorithms:
    - ecdsa_secp256r1_sha256
    - rsa_pkcs1_sha256)EOF",
       TEST_SAN_DNS_ECDSA_1_CERT_256_HASH},
      // TLS 1.2 clients tell the curves they support in supported_groups, and that they support RSA
      // by offering an RSA cipher suite.
      {"TLS 1.2 P-256 and P-384", R"EOF(
    tls_minimum_protocol_version: TLSv1_2
    tls_maximum_protocol_version: TLSv1_2
    cipher_suites:
    - ECDHE-ECDSA-AES128-GCM-SHA256
    - ECDHE-RSA-AES128-GCM-SHA256
    ecdh_curves:
    - P-256
    - P-384)EOF",
       TEST_SAN_DNS_ECDSA_P384_1_CERT_256_HASH},
      {"TLS 1.2 P-256", R"EOF(
    tls_minimum_protocol_version: TLSv1_2
    tls_maximum_protocol_version: TLSv1_2
    cipher_suites:
    - ECDHE-ECDSA-AES128-GCM-SHA256
    - ECDHE-RSA-AES128-GCM-SHA256
    ecdh_curves:
    - P-256)EOF",
       TEST_SAN_DNS_RSA_4096_1_CERT_256_HASH},
      {"TLS 1.2 P-256 without RSA cipher suites", R"EOF(
    tls_minimum_protocol_version: TLSv1_2
    tls_maximum_protocol_version: TLSv1_2
    cipher_suites:
    - ECDHE-ECDSA-AES128-GCM-SHA256
    ecdh_curves:
    - P-256)EOF",
       TEST_SAN_DNS_ECDSA_1_CERT_256_HASH},
      // With ECDHE key exchange, an RSA key also requires an RSA signature algorithm.
      {"TLS 1.2 P-256 without RSA signature algorithms", R"EOF(
    tls_minimum_protocol_version: TLSv1_2
    tls_maximum_protocol_version: TLSv1_2
    cipher_suites:
    - ECDHE-ECDSA-AES128-GCM-SHA256
    - ECDHE-RSA-AES128-GCM-SHA256
    ecdh_curves:
    - P-256
    signature_algorithms:
    - ecdsa_secp256r1_sha256)EOF",
       TEST_SAN_DNS_ECDSA_1_CERT_256_HASH},
      // So does RSA key exchange, although it signs nothing.
      {"TLS 1.2 RSA key exchange without RSA signature algorithms",
       R"EOF(
    tls_minimum_protocol_version: TLSv1_2
    tls_maximum_protocol_version: TLSv1_2
    cipher_suites:
    - ECDHE-ECDSA-AES128-GCM-SHA256
    - AES128-GCM-SHA256
    ecdh_curves:
    - P-256
    signature_algorithms:
    - ecdsa_secp256r1_sha256)EOF",
       TEST_SAN_DNS_ECDSA_1_CERT_256_HASH, R"EOF(
    tls_params:
      cipher_suites:
      - ECDHE-ECDSA-AES128-GCM-SHA256
      - AES128-GCM-SHA256
)EOF"},
  };
  for (const auto& test_case : test_cases) {
    SCOPED_TRACE(test_case.description);
    TestUtilOptions test_options(
        keyPreferenceClientCtxYaml("server1.example.com", test_case.tls_params,
                                   test_case.expected_cert_hash),
        absl::StrCat(kServer1EcdsaAndRsaCerts, test_case.server_tls_params), true, version_);
    testUtil(test_options);
  }
}

// A wildcard server name can also have a certificate for each key type and size.
TEST_P(SslSocketTest, MultiCertPreferStrongerKeysForWildcard) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "true"}});
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_wildcard_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_wildcard_dns_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_wildcard_dns_rsa_4096_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_rsa_4096_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"
)EOF";
  const std::vector<KeyPreferenceTestCase> test_cases = {
      // A certificate for the exact name is selected over the ones for the wildcard name, though
      // their keys are stronger.
      {"exact name", std::string(kTls13WithP256), TEST_SAN_DNS_ECDSA_1_CERT_256_HASH},
      // The client does not support the certificate for the exact name.
      {"wildcard", std::string(kTls13WithRsaOnly), TEST_SAN_WILDCARD_DNS_RSA_4096_CERT_256_HASH},
  };
  for (const auto& test_case : test_cases) {
    SCOPED_TRACE(test_case.description);
    TestUtilOptions test_options(keyPreferenceClientCtxYaml("server1.example.com",
                                                            test_case.tls_params,
                                                            test_case.expected_cert_hash),
                                 server_ctx_yaml, true, version_);
    testUtil(test_options);
  }

  // Without the key preference, only the first RSA certificate is used for the wildcard name.
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "false"}});
  TestUtilOptions test_options(keyPreferenceClientCtxYaml("www.example.com",
                                                          std::string(kTls13WithRsaOnly),
                                                          TEST_SAN_WILDCARD_DNS_CERT_256_HASH),
                               server_ctx_yaml, true, version_);
  testUtil(test_options);
}

// Without SNI, a client gets the certificate with the most preferred key that it supports, of all
// the certificates: ECDSA with P-384 or larger, then RSA 4096, then the weaker RSA 3072, P-256 and
// RSA 2048.
TEST_P(SslSocketTest, MultiCertPreferStrongerKeysWithoutSni) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "true"}});
  // The weaker keys are first, so that the preference does not depend on the order.
  const std::vector<std::string> all_certs = {
      "selfsigned",          "selfsigned_rsa_3072",   "selfsigned_ecdsa_p256",
      "selfsigned_rsa_4096", "selfsigned_ecdsa_p384", "selfsigned_ecdsa_p521"};
  struct TestCase {
    std::string description;
    std::vector<std::string> certs;
    std::string tls_params;
    std::string expected_cert_hash;
  };
  const std::vector<TestCase> test_cases = {
      {"P-521", all_certs, R"EOF(
    tls_minimum_protocol_version: TLSv1_3
    tls_maximum_protocol_version: TLSv1_3
    signature_algorithms:
    - ecdsa_secp256r1_sha256
    - ecdsa_secp384r1_sha384
    - ecdsa_secp521r1_sha512
    - rsa_pss_rsae_sha256)EOF",
       TEST_SELFSIGNED_ECDSA_P521_CERT_256_HASH},
      {"P-384", all_certs, std::string(kTls13WithP256AndP384),
       TEST_SELFSIGNED_ECDSA_P384_CERT_256_HASH},
      {"RSA 4096 over P-256", all_certs, std::string(kTls13WithP256),
       TEST_SELFSIGNED_RSA_4096_CERT_256_HASH},
      {"RSA 3072 over P-256",
       {"selfsigned", "selfsigned_ecdsa_p256", "selfsigned_rsa_3072"},
       std::string(kTls13WithP256),
       TEST_SELFSIGNED_RSA_3072_CERT_256_HASH},
      {"P-256 over RSA 2048",
       {"selfsigned", "selfsigned_ecdsa_p256"},
       std::string(kTls13WithP256),
       TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH},
  };
  for (const auto& test_case : test_cases) {
    SCOPED_TRACE(test_case.description);
    TestUtilOptions test_options(
        keyPreferenceClientCtxYaml("", test_case.tls_params, test_case.expected_cert_hash),
        keyPreferenceServerCtxYaml(test_case.certs), true, version_);
    testUtil(test_options);
  }
}

#ifndef ENVOY_SSL_OPENSSL
// Ed25519 certificates are not tested with the OpenSSL compatibility layer.

// A certificate with a key type other than ECDSA and RSA, here Ed25519, is only selected for a TLS
// 1.3 client that offers a signature algorithm for it, and is preferred over RSA 2048.
TEST_P(SslSocketTest, MultiCertSelectOtherKeyTypeForTls13Clients) {
  if (FIPS_mode()) {
    GTEST_SKIP() << "Ed25519 certificates are not supported in FIPS mode";
  }
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "true"}});
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ed25519_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ed25519_1_key.pem"
)EOF";
  const std::vector<KeyPreferenceTestCase> test_cases = {
      {"TLS 1.3 Ed25519", R"EOF(
    tls_minimum_protocol_version: TLSv1_3
    tls_maximum_protocol_version: TLSv1_3
    signature_algorithms:
    - ed25519
    - rsa_pss_rsae_sha256)EOF",
       TEST_SAN_DNS_ED25519_1_CERT_256_HASH},
      {"TLS 1.3 RSA", std::string(kTls13WithRsaOnly), TEST_SAN_DNS_RSA_1_CERT_256_HASH},
      {"TLS 1.2", R"EOF(
    tls_minimum_protocol_version: TLSv1_2
    tls_maximum_protocol_version: TLSv1_2
    signature_algorithms:
    - ed25519
    - rsa_pss_rsae_sha256)EOF",
       TEST_SAN_DNS_RSA_1_CERT_256_HASH},
  };
  for (const auto& test_case : test_cases) {
    SCOPED_TRACE(test_case.description);
    TestUtilOptions test_options(keyPreferenceClientCtxYaml("server1.example.com",
                                                            test_case.tls_params,
                                                            test_case.expected_cert_hash),
                                 server_ctx_yaml, true, version_);
    testUtil(test_options);
  }
}

// With envoy.reloadable_features.tls_certificate_key_preference disabled, of the certificates with
// keys other than ECDSA for a server name, the first one loaded is selected.
TEST_P(SslSocketTest, MultiCertKeyPreferenceDisabledOtherKeyTypes) {
  if (FIPS_mode()) {
    GTEST_SKIP() << "Ed25519 certificates are not supported in FIPS mode";
  }
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "false"}});
  const std::string tls_params = R"EOF(
    tls_minimum_protocol_version: TLSv1_3
    tls_maximum_protocol_version: TLSv1_3
    signature_algorithms:
    - ed25519
    - rsa_pss_rsae_sha256)EOF";
  const std::vector<std::pair<std::vector<std::string>, std::string>> test_cases = {
      {{"san_dns_ed25519_1", "san_dns_rsa_1"}, TEST_SAN_DNS_ED25519_1_CERT_256_HASH},
      {{"san_dns_rsa_1", "san_dns_ed25519_1"}, TEST_SAN_DNS_RSA_1_CERT_256_HASH},
  };
  for (const auto& [certs, expected_cert_hash] : test_cases) {
    SCOPED_TRACE(certs[0]);
    TestUtilOptions test_options(
        keyPreferenceClientCtxYaml("server1.example.com", tls_params, expected_cert_hash),
        keyPreferenceServerCtxYaml(certs), true, version_);
    testUtil(test_options);
  }
}

// A certificate for the wildcard name that the client supports is selected over the fallback to an
// unsupported one for the exact name, here an Ed25519 certificate for a TLS 1.2 client.
TEST_P(SslSocketTest, MultiCertPrefersSupportedWildcardOverFallback) {
  if (FIPS_mode()) {
    GTEST_SKIP() << "Ed25519 certificates are not supported in FIPS mode";
  }
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "true"}});
  TestUtilOptions test_options(
      keyPreferenceClientCtxYaml("server1.example.com", R"EOF(
    tls_minimum_protocol_version: TLSv1_2
    tls_maximum_protocol_version: TLSv1_2)EOF",
                                 TEST_SAN_WILDCARD_DNS_CERT_256_HASH),
      keyPreferenceServerCtxYaml({"san_dns_ed25519_1", "san_wildcard_dns"}), true, version_);
  testUtil(test_options);
}
#endif

// With envoy.reloadable_features.tls_certificate_key_preference disabled, only the first ECDSA
// certificate and the first RSA certificate are used for a server name.
TEST_P(SslSocketTest, MultiCertKeyPreferenceDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "false"}});
  const std::vector<KeyPreferenceTestCase> test_cases = {
      {"P-256 and P-384", std::string(kTls13WithP256AndP384), TEST_SAN_DNS_ECDSA_1_CERT_256_HASH},
      {"RSA", std::string(kTls13WithRsaOnly), TEST_SAN_DNS_RSA_1_CERT_256_HASH},
  };
  for (const auto& test_case : test_cases) {
    SCOPED_TRACE(test_case.description);
    TestUtilOptions test_options(keyPreferenceClientCtxYaml("server1.example.com",
                                                            test_case.tls_params,
                                                            test_case.expected_cert_hash),
                                 std::string(kServer1EcdsaAndRsaCerts), true, version_);
    testUtil(test_options);
  }
}

// If the client supports none of the certificates for its server name, a certificate for the name
// that is not ECDSA is used rather than one for another name, since the client's support for it is
// only inferred from the ClientHello. Here the RSA certificate enables an RSA cipher suite in its
// own tls_params, which the support check does not see, and the first certificate is for another
// name.
TEST_P(SslSocketTest, MultiCertFallsBackToCertForServerName) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "true"}});
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-ECDSA-AES128-GCM-SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_2_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
      tls_params:
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256
)EOF";
  TestUtilOptions test_options(keyPreferenceClientCtxYaml("server1.example.com", R"EOF(
    tls_minimum_protocol_version: TLSv1_2
    tls_maximum_protocol_version: TLSv1_2
    cipher_suites:
    - ECDHE-RSA-AES128-GCM-SHA256)EOF",
                                                          TEST_SAN_DNS_RSA_1_CERT_256_HASH),
                               server_ctx_yaml, true, version_);
  testUtil(test_options);
}

// On SNI match, the RSA certificate will be selected if ECDSA cert is not present.
TEST_P(SslSocketTest, MultiCertPickRSAOnSniMatch) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_2_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_2_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSni("server1.example.com"));
}

// On SNI mismatch, if full scan is disabled, validate that the first cert is used.
TEST_P(SslSocketTest, MultiCertWithFullScanDisabledOnSniMismatch) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "nomatch.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_NO_SAN_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  // The validation succeeds with the default cert that does not match to SNI, because Envoy does
  // not define the criteria that how to validate cert SAN based on SNI .
  testUtil(test_options.setExpectedSni("nomatch.example.com"));
}

// On SNI mismatch, full scan will be executed if it is enabled, validate that ECDSA cert is
// preferred over RSA cert.
TEST_P(SslSocketTest, MultiCertPreferEcdsaWithFullScanEnabledOnSniMismatch) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "nomatch.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_ECDSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"
  full_scan_certs_on_sni_mismatch: true
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  // The validation succeeds with the certificate that does not match to SNI, because Envoy does not
  // define the criteria that how to validate cert SAN based on SNI .
  testUtil(test_options.setExpectedSni("nomatch.example.com"));
}

// No certificate-level tls_params: context-level tls_params still apply. Context restricts to
// AES128; client offers both AES128 and AES256 — AES128 is negotiated via context-level params.
TEST_P(SslSocketTest, ContextLevelTlsParamsInheritedWhenNoCertLevelParams) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES256-GCM-SHA384
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_2
      tls_maximum_protocol_version: TLSv1_2
      cipher_suites:
      - ECDHE-RSA-AES128-GCM-SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options);
}

// Certificate-level tls_params applied: cert restricts to AES128 only. Client offering only AES256
// fails to connect, proving certificate-level tls_params are enforced (not just the context-level
// defaults).
TEST_P(SslSocketTest, PerCertTlsParamsApplied) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES256-GCM-SHA384
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256
        ecdh_curves:
        - P-256
)EOF";

  // Client offers only AES256, cert's tls_params restricts to AES128 — no common cipher.
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("").setExpectedTransportFailureReasonContains(
      SSL_SELECT("HANDSHAKE_FAILURE_ON_CLIENT_HELLO", "ssl/tls alert handshake failure")));
}

// Per-cert tls_params: cert restricts signature algorithms to a set the client does not support.
// No common signature algorithm causes the handshake to fail.
TEST_P(SslSocketTest, PerCertTlsParamsSigAlgsApplied) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256
        signature_algorithms:
        - rsa_pss_rsae_sha256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256
        ecdh_curves:
        - P-256
        signature_algorithms:
        - rsa_pss_rsae_sha384
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("").setExpectedTransportFailureReasonContains(
      SSL_SELECT("HANDSHAKE_FAILURE_ON_CLIENT_HELLO", "ssl/tls alert handshake failure")));
}

// Per-cert tls_params: cert sets compliance_policies. Client cipher incompatible with FIPS policy
// causes connection failure, covering the compliance policy branch in applyTlsParamsToSsl.
TEST_P(SslSocketTest, PerCertTlsParamsCompliancePolicyApplied) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-CHACHA20-POLY1305
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-CHACHA20-POLY1305
        ecdh_curves:
        - P-256
        compliance_policies:
        - FIPS_202205
)EOF";

  // FIPS policy disallows CHACHA20-POLY1305 — no common cipher, handshake fails.
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("ssl.connection_error"));
}

// Per-cert tls_params: cert sets max=TLSv1_2. Client requires TLSv1.3 — version mismatch,
// handshake fails. Proves max_protocol_version TLSv1_2 on the cert is enforced.
TEST_P(SslSocketTest, PerCertTlsParamsMaxVersionApplied) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_3
        tls_maximum_protocol_version: TLSv1_3
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
)EOF";

  // Context allows TLSv1.3 by default, but cert's tls_params cap it at TLSv1.2 — mismatch.
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("").setExpectedTransportFailureReasonContains(
      SSL_SELECT("TLSV1_ALERT_PROTOCOL_VERSION", "tlsv1 alert protocol version")));
}

// Per-cert tls_params: cert restricts ecdh_curves to P-384. Client only supports P-256 — no
// common curve, handshake fails. Exercises the ecdh_curves branch in applyTlsParamsToSsl.
TEST_P(SslSocketTest, PerCertTlsParamsEcdhCurvesApplied) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256
        ecdh_curves:
        - P-256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256
        ecdh_curves:
        - P-384
)EOF";

  // Client only supports P-256 but cert's tls_params restricts to P-384 — no common curve.
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("").setExpectedTransportFailureReasonContains(
      SSL_SELECT("HANDSHAKE_FAILURE_ON_CLIENT_HELLO", "ssl/tls alert handshake failure")));
}

// Certificate-level tls_params with a TLS 1.3 handshake: cert restricts to TLSv1_3 only, client max
// is 1.3. Confirms that certificate-level tls_params are applied correctly and a TLS 1.3 connection
// succeeds.
TEST_P(SslSocketTest, PerCertTlsParamsTls13Succeeds) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  auto* server_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  // Context allows TLSv1_2-TLSv1_3; cert's tls_params restrict to TLSv1_3 only.
  tls_context.mutable_common_tls_context()->mutable_tls_params()->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  tls_context.mutable_common_tls_context()->mutable_tls_params()->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_cert->mutable_tls_params()->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_cert->mutable_tls_params()->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_ctx.set_sni("server1.example.com");

  TestUtilOptionsV2 test_options(listener, client_ctx, true, version_);
  testUtilV2(test_options.setExpectedProtocolVersion("TLSv1.3")
                 .setExpectedServerStats("ssl.versions.TLSv1.3")
                 .setExpectedClientStats("ssl.versions.TLSv1.3")
                 .setExpectedRequestedServerName("server1.example.com"));
}

// Certificate-level tls_params: cert sets min=TLSv1_3 while the context allows TLSv1_2 and up. A
// client that only offers TLSv1_2 cannot negotiate, proving the certificate-level min is enforced.
TEST_P(SslSocketTest, PerCertTlsParamsMinVersionApplied) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_2
      tls_maximum_protocol_version: TLSv1_3
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"
      tls_params:
        tls_minimum_protocol_version: TLSv1_3
)EOF";

  // Context floor is TLSv1_2, but cert's tls_params raise it to TLSv1_3 — client offering only
  // TLSv1_2 cannot negotiate.
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("").setExpectedTransportFailureReasonContains(
      SSL_SELECT("TLSV1_ALERT_PROTOCOL_VERSION", "tlsv1 alert protocol version")));
}

// Certificate-level tls_params under a TLS 1.3 handshake: cert restricts to one signature
// algorithm; client offers a different one — no common algorithm, handshake fails.
// Exercises the signature_algorithms branch in applyTlsParamsToSsl at TLS 1.3.
TEST_P(SslSocketTest, PerCertTlsParamsSigAlgsTls13Fails) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  auto* server_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  server_cert->mutable_tls_params()->add_signature_algorithms("rsa_pss_rsae_sha384");
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->add_signature_algorithms(
      "rsa_pss_rsae_sha256");
  client_ctx.set_sni("server1.example.com");

  TestUtilOptionsV2 test_options(listener, client_ctx, false, version_);
  testUtilV2(test_options.setExpectedServerStats("ssl.connection_error")
                 .setExpectedTransportFailureReasonContains(SSL_SELECT(
                     "HANDSHAKE_FAILURE_ON_CLIENT_HELLO", "ssl/tls alert handshake failure")));
}

// Certificate-level tls_params under a TLS 1.3 handshake: cert restricts ecdh_curves to P-521.
// Client supports only X25519 and P-256 — no common group, handshake fails.
// Exercises the ecdh_curves branch in applyTlsParamsToSsl at TLS 1.3 (key_share/supported_groups).
TEST_P(SslSocketTest, PerCertTlsParamsEcdhCurvesTls13Fails) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  auto* server_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  server_cert->mutable_tls_params()->add_ecdh_curves("P-521");
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->add_ecdh_curves("X25519");
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->add_ecdh_curves("P-256");
  client_ctx.set_sni("server1.example.com");

  TestUtilOptionsV2 test_options(listener, client_ctx, false, version_);
  testUtilV2(test_options.setExpectedServerStats("ssl.connection_error")
                 .setExpectedTransportFailureReasonContains(SSL_SELECT(
                     "HANDSHAKE_FAILURE_ON_CLIENT_HELLO", "ssl/tls alert handshake failure")));
}

// Certificate-level tls_params under a TLS 1.3 handshake: cert sets compliance_policies:
// FIPS_202205. FIPS_202205 at TLS 1.3 restricts permitted groups to P-256/P-384; a client
// restricted to X25519 only finds no common group, handshake fails. Exercises compliance_policy
// application in applyTlsParamsToSsl at TLS 1.3.
TEST_P(SslSocketTest, PerCertTlsParamsCompliancePolicyTls13Fails) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  auto* server_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  server_cert->mutable_tls_params()->add_compliance_policies(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::FIPS_202205);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  // X25519 is not permitted under FIPS_202205; no common group, handshake fails.
  client_ctx.mutable_common_tls_context()->mutable_tls_params()->add_ecdh_curves("X25519");
  client_ctx.set_sni("server1.example.com");

  TestUtilOptionsV2 test_options(listener, client_ctx, false, version_);
  testUtilV2(test_options.setExpectedServerStats("ssl.connection_error")
                 .setExpectedTransportFailureReasonContains(SSL_SELECT(
                     "HANDSHAKE_FAILURE_ON_CLIENT_HELLO", "ssl/tls alert handshake failure")));
}

// Certificate selection does not consider certificate-level tls_params, which are applied to the
// per-connection SSL object only after a certificate has been chosen. So a certificate whose params
// contradict the reason it was selected fails the handshake rather than falling back to another
// certificate. Here the ECDSA cert is preferred because the client is ECDSA-capable, but its own
// cipher_suites permit only RSA authentication, so no cipher is usable and the unrestricted RSA
// cert is never tried.
TEST_P(SslSocketTest, PerCertCipherOverrideContradictingSelectionFails) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  auto* ecdsa_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  ecdsa_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"));
  ecdsa_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"));
  ecdsa_cert->mutable_tls_params()->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");

  auto* rsa_cert = tls_context.mutable_common_tls_context()->add_tls_certificates();
  rsa_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  rsa_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_ECDSA_1_CERT_256_HASH);
  auto* client_params = client_ctx.mutable_common_tls_context()->mutable_tls_params();
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  client_params->add_cipher_suites("ECDHE-ECDSA-AES128-GCM-SHA256");
  client_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
  client_ctx.set_sni("server1.example.com");

  TestUtilOptionsV2 test_options(listener, client_ctx, false, version_);
  testUtilV2(test_options.setExpectedServerStats("ssl.connection_error")
                 .setExpectedTransportFailureReasonContains(SSL_SELECT(
                     "HANDSHAKE_FAILURE_ON_CLIENT_HELLO", "ssl/tls alert handshake failure")));
}

// Certificate-level tls_params are overrides, not additional constraints, so a certificate can
// lower the context floor. The context permits TLSv1.3 only, the certificate lowers its minimum to
// TLSv1_2 and leaves the maximum inherited, and a TLSv1.2-only client negotiates successfully. This
// is the weakening the API documentation warns about.
TEST_P(SslSocketTest, PerCertTlsParamsLowerMinVersionBelowContextFloor) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_cert->mutable_tls_params()->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client_ctx.mutable_common_tls_context()->mutable_tls_params();
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  testUtilV2(createProtocolTestOptions(listener, client_ctx, version_, "TLSv1.2"));
}

// A certificate-level maximum above the context ceiling raises it. The context permits TLSv1.2
// only, the certificate raises its maximum to TLSv1_3 and leaves the minimum inherited, and a
// TLSv1.3-only client negotiates successfully.
TEST_P(SslSocketTest, PerCertTlsParamsRaiseMaxVersionAboveContextCeiling) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  server_cert->mutable_tls_params()->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client_ctx.mutable_common_tls_context()->mutable_tls_params();
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  testUtilV2(createProtocolTestOptions(listener, client_ctx, version_, "TLSv1.3"));
}

// A certificate-level cipher suite that the context-level list excludes is still usable: the
// certificate's list replaces the context's rather than intersecting with it. The client offers
// only the certificate-level suite, which the context alone would have rejected.
TEST_P(SslSocketTest, PerCertTlsParamsAddCipherExcludedByContext) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  server_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
  server_cert->mutable_tls_params()->add_cipher_suites("ECDHE-RSA-AES256-GCM-SHA384");
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client_ctx.mutable_common_tls_context()->mutable_tls_params();
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  client_params->add_cipher_suites("ECDHE-RSA-AES256-GCM-SHA384");
  TestUtilOptionsV2 test_options(listener, client_ctx, true, version_);
  const std::string stats = "ssl.ciphers.ECDHE-RSA-AES256-GCM-SHA384";
  testUtilV2(test_options.setExpectedCiphersuite("ECDHE-RSA-AES256-GCM-SHA384")
                 .setExpectedServerStats(stats)
                 .setExpectedClientStats(stats));
}

// A certificate that sets only cipher_suites keeps the context-level values for every other field.
// The context restricts curves to P-384 and pins TLSv1.2, and the certificate narrows the ciphers
// to AES256 only. The negotiated suite proves the certificate-level field was applied, while the
// negotiated group and version prove the unset fields were inherited: the client offers X25519
// first, which the default curve list would have permitted had the context value been dropped.
TEST_P(SslSocketTest, PerCertTlsParamsPartialOverrideInheritsUnsetFields) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/san_dns_rsa_1_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  server_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
  server_params->add_cipher_suites("ECDHE-RSA-AES256-GCM-SHA384");
  server_params->add_ecdh_curves("P-384");
  server_cert->mutable_tls_params()->add_cipher_suites("ECDHE-RSA-AES256-GCM-SHA384");
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx;
  client_ctx.mutable_common_tls_context()
      ->mutable_validation_context()
      ->add_verify_certificate_hash(TEST_SAN_DNS_RSA_1_CERT_256_HASH);
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client_ctx.mutable_common_tls_context()->mutable_tls_params();
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  // AES128 is offered first, so the certificate-level list is what forces AES256.
  client_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
  client_params->add_cipher_suites("ECDHE-RSA-AES256-GCM-SHA384");
  client_params->add_ecdh_curves("X25519");
  client_params->add_ecdh_curves("P-256");
  client_params->add_ecdh_curves("P-384");
  TestUtilOptionsV2 test_options(listener, client_ctx, true, version_);
  testUtilV2(test_options.setExpectedCiphersuite("ECDHE-RSA-AES256-GCM-SHA384")
                 .setExpectedTlsGroup("P-384")
                 .setExpectedProtocolVersion("TLSv1.2"));
}

// EC cert is selected for a no-EC-capable client.
TEST_P(SslSocketTest, CertWithNotECCapable) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    sni: "server1.example.com"
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SAN_DNS_ECDSA_1_CERT_256_HASH);
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_ecdsa_1_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  // TODO(luyao): We might need to modify ssl socket to set proper stats for failed handshake
  testUtil(test_options.setExpectedServerStats("")
               .setExpectedSni("server1.example.com")
               .setExpectedTransportFailureReasonContains(SSL_SELECT(
                   "HANDSHAKE_FAILURE_ON_CLIENT_HELLO", "ssl/tls alert handshake failure")));
}

TEST_P(SslSocketTest, GetUriWithLocalUriSan) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedLocalUri("spiffe://lyft.com/test-team")
               .setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL));
}

TEST_P(SslSocketTest, GetDnsWithLocalDnsSan) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.no_certificate")
               .setExpectNoCert()
               .setExpectNoCertChain()
               .setExpectedLocalDns("server1.example.com"));
}

TEST_P(SslSocketTest, GetIpWithLocalIpSan) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_ip_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_ip_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.no_certificate")
               .setExpectNoCert()
               .setExpectNoCertChain()
               .setExpectedLocalIp("1.1.1.1"));
}

TEST_P(SslSocketTest, GetEmailWithLocalEmailSan) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/spiffe_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/spiffe_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.no_certificate")
               .setExpectNoCert()
               .setExpectNoCertChain()
               .setExpectedLocalEmail("envoy@example.com"));
}

TEST_P(SslSocketTest, GetOthernameWithLocalOthernameSan) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_othername_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_othername_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.no_certificate")
               .setExpectNoCert()
               .setExpectNoCertChain()
               .setExpectedLocalOthername("server1.example.com"));
}

TEST_P(SslSocketTest, GetSubjectsWithBothCerts) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  auto expected_parsed_peer_subject = std::make_unique<Ssl::ParsedX509Name>();
  expected_parsed_peer_subject->commonName_ = "Test Server";
  expected_parsed_peer_subject->organizationName_.push_back("Lyft");
  testUtil(test_options.setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL)
               .setExpectedPeerIssuer(
                   "CN=Test CA,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US")
               .setExpectedPeerSubject(
                   "CN=Test Server,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US")
               .setExpectedParsedPeerSubject(std::move(expected_parsed_peer_subject))
               .setExpectedLocalSubject(
                   "CN=Test Server,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US"));
}

TEST_P(SslSocketTest, GetOidsWithBothCerts) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/extensions_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/extensions_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_EXTENSIONS_CERT_SERIAL)
               .setExpectedPeerOids({"2.5.29.14", "2.5.29.15", "2.5.29.19", "2.5.29.35",
                                     "2.5.29.37", "1.2.3.4.5.6.7.8", "1.2.3.4.5.6.7.9"})
               .setExpectedLocalOids({"2.5.29.14"}));
}

TEST_P(SslSocketTest, GetOidsWithLocalNoExtensionCert) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_extension_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_extension_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.no_certificate")
               .setExpectNoCert()
               .setExpectNoCertChain()
               .setExpectedLocalOids({}));
}

TEST_P(SslSocketTest, GetPeerCert) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  std::string expected_peer_cert = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"));
  auto expected_parsed_peer_subject = std::make_unique<Ssl::ParsedX509Name>();
  expected_parsed_peer_subject->commonName_ = "Test Server";
  expected_parsed_peer_subject->organizationName_.push_back("Lyft");
  testUtil(test_options.setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL)
               .setExpectedPeerIssuer(
                   "CN=Test CA,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US")
               .setExpectedPeerSubject(
                   "CN=Test Server,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US")
               .setExpectedParsedPeerSubject(std::move(expected_parsed_peer_subject))
               .setExpectedLocalSubject(
                   "CN=Test Server,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US")
               .setExpectedPeerCert(expected_peer_cert));
}

TEST_P(SslSocketTest, GetPeerCertAcceptUntrusted) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"
      trust_chain_verification: ACCEPT_UNTRUSTED
  require_client_certificate: true
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  std::string expected_peer_cert = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"));
  auto expected_parsed_peer_subject = std::make_unique<Ssl::ParsedX509Name>();
  expected_parsed_peer_subject->commonName_ = "Test Server";
  expected_parsed_peer_subject->organizationName_.push_back("Lyft");
  testUtil(test_options.setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL)
               .setExpectedPeerIssuer(
                   "CN=Test CA,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US")
               .setExpectedPeerSubject(
                   "CN=Test Server,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US")
               .setExpectedParsedPeerSubject(std::move(expected_parsed_peer_subject))
               .setExpectedLocalSubject(
                   "CN=Test Server,OU=Lyft Engineering,O=Lyft,L=San Francisco,ST=California,C=US")
               .setExpectedPeerCert(expected_peer_cert));
}

TEST_P(SslSocketTest, NoCertUntrustedNotPermitted) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"
      trust_chain_verification: VERIFY_TRUST_CHAIN
      verify_certificate_hash: "0000000000000000000000000000000000000000000000000000000000000000"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats("ssl.fail_verify_no_cert"));
}

TEST_P(SslSocketTest, NoCertUntrustedPermitted) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"
      trust_chain_verification: ACCEPT_UNTRUSTED
      verify_certificate_hash: "0000000000000000000000000000000000000000000000000000000000000000"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.no_certificate")
               .setExpectNoCert()
               .setExpectNoCertChain());
}

TEST_P(SslSocketTest, GetPeerCertChain) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  std::string expected_peer_cert_chain = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/no_san_chain.pem"));
  testUtil(test_options.setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL)
               .setExpectedPeerCertChain(expected_peer_cert_chain));
}

// Verify that pemEncodedValidatedPeerCertificateChain() returns the chain Envoy built
// and validated even when the peer presents a chain in the wrong order with a decoy CA.
// The client sends leaf (san_dns3) + Root CA (decoy) + Intermediate CA; BoringSSL re-orders and
// completes the path, so the validated chain is leaf + Intermediate CA + Root CA - both a
// different order and a different set from what the peer sent.
TEST_P(SslSocketTest, GetValidatedPeerCertChainWithIntermediate) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_with_decoy_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  require_client_certificate: true
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  // The validated chain is leaf + Intermediate CA + Root CA, in that order.
  const std::string expected_validated_chain =
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/san_dns3_cert.pem")) +
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
          "{{ test_rundir }}/test/common/tls/test_data/intermediate_ca_cert.pem")) +
      TestEnvironment::readFileToStringForTest(
          TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  testUtil(test_options.setExpectedSerialNumber(TEST_SAN_DNS3_CERT_SERIAL)
               .setExpectedValidatedPeerCertChain(expected_validated_chain)
               .setExpectedSha256PeerCertificateIssuerDigest(TEST_INTERMEDIATE_CA_CERT_256_HASH)
               .setExpectedSerialNumberPeerCertificateIssuer(TEST_INTERMEDIATE_CA_CERT_SERIAL));
}

TEST_P(SslSocketTest, GetIssueExpireTimesPeerCert) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
)EOF";
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL)
               .setExpectedValidFromTimePeerCert(TEST_NO_SAN_CERT_NOT_BEFORE)
               .setExpectedExpirationTimePeerCert(TEST_NO_SAN_CERT_NOT_AFTER));
}

TEST_P(SslSocketTest, FailedClientAuthCaVerificationNoClientCert) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats("ssl.fail_verify_no_cert"));
}

TEST_P(SslSocketTest, FailedClientAuthCaVerification) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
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

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(SSL_SELECT(X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY,
                                                 X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT)));
}

TEST_P(SslSocketTest, FailedClientAuthSanVerificationNoClientCert) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      match_typed_subject_alt_names:
      - san_type: DNS
        matcher:
          exact: "example.com"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats("ssl.fail_verify_no_cert"));
}

TEST_P(SslSocketTest, FailedClientAuthSanVerification) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      match_typed_subject_alt_names:
      - san_type: DNS
        matcher:
          exact: "example.com"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats("ssl.fail_verify_san"));
}

TEST_P(SslSocketTest, X509ExtensionsCertificateSerialNumber) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/extensions_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/extensions_key.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/extensions_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/extensions_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSerialNumber(TEST_EXTENSIONS_CERT_SERIAL));
}

// By default, expired certificates are not permitted.
TEST_P(SslSocketTest, FailedClientCertificateDefaultExpirationVerification) {
  envoy::config::listener::v3::Listener listener;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  configureServerAndExpiredClientCertificate(listener, client, /*server_config=*/{});

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
          .setExpectedTransportFailureReasonContains(
              SSL_SELECT("SSLV3_ALERT_CERTIFICATE_EXPIRED", "ssl/tls alert certificate expired")));
}

// Expired certificates will not be accepted when explicitly disallowed via
// allow_expired_certificate.
TEST_P(SslSocketTest, FailedClientCertificateExpirationVerification) {
  envoy::config::listener::v3::Listener listener;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  OptionalServerConfig server_config;
  server_config.allow_expired_cert = false;
  configureServerAndExpiredClientCertificate(listener, client, server_config);

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
          .setExpectedTransportFailureReasonContains(
              SSL_SELECT("SSLV3_ALERT_CERTIFICATE_EXPIRED", "ssl/tls alert certificate expired")));
}

// Expired certificates will be accepted when explicitly allowed via allow_expired_certificate.
TEST_P(SslSocketTest, ClientCertificateExpirationAllowedVerification) {
  envoy::config::listener::v3::Listener listener;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  OptionalServerConfig server_config;
  server_config.allow_expired_cert = true;
  configureServerAndExpiredClientCertificate(listener, client, server_config);

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedTransportFailureReasonContains("SSLV3_ALERT_CERTIFICATE_EXPIRED"));
}

// Allow expired certificates, but add a certificate hash requirement so it still fails.
TEST_P(SslSocketTest, FailedClientCertAllowExpiredBadHashVerification) {
  envoy::config::listener::v3::Listener listener;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  OptionalServerConfig server_config;
  server_config.allow_expired_cert = true;
  server_config.cert_hash = "0000000000000000000000000000000000000000000000000000000000000000";
  configureServerAndExpiredClientCertificate(listener, client, server_config);

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_cert_hash")
          .setExpectedClientCertUri("spiffe://lyft.com/test-team")
          .setExpectedTransportFailureReasonContains("TLSV1.*_BAD_CERTIFICATE_HASH_VALUE"));
}

// Allow expired certificates, but use the wrong CA so it should fail still.
TEST_P(SslSocketTest, FailedClientCertAllowServerExpiredWrongCAVerification) {
  envoy::config::listener::v3::Listener listener;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  OptionalServerConfig server_config;
  server_config.allow_expired_cert = true;
  // Fake CA is not used to sign the client's certificate.
  server_config.trusted_ca = "{{ test_rundir "
                             "}}/test/common/tls/test_data/fake_ca_cert.pem";
  configureServerAndExpiredClientCertificate(listener, client, server_config);

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
          .setExpectedTransportFailureReasonContains("TLSV1_ALERT_UNKNOWN_CA"));
}

TEST_P(SslSocketTest, ClientCertificateHashVerification) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  const std::string server_ctx_yaml = absl::StrCat(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      verify_certificate_hash: ")EOF",
                                                   TEST_SAN_URI_CERT_256_HASH, "\"");

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
               .setExpectedSerialNumber(TEST_SAN_URI_CERT_SERIAL));
}

TEST_P(SslSocketTest, ClientCertificateHashVerificationNoCA) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  const std::string server_ctx_yaml = absl::StrCat(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      verify_certificate_hash: ")EOF",
                                                   TEST_SAN_URI_CERT_256_HASH, "\"");

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
               .setExpectedSerialNumber(TEST_SAN_URI_CERT_SERIAL));
}

TEST_P(SslSocketTest, ClientCertificateHashListVerification) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_hash(TEST_SAN_URI_CERT_256_HASH);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_SAN_DNS_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, ClientCertificateHashListVerificationNoCA) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_hash(TEST_SAN_URI_CERT_256_HASH);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_SAN_DNS_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateHashVerificationNoClientCertificate) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = absl::StrCat(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      verify_certificate_hash: ")EOF",
                                                   TEST_SAN_URI_CERT_256_HASH, "\"");

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats("ssl.fail_verify_no_cert"));
}

TEST_P(SslSocketTest, FailedClientCertificateHashVerificationNoCANoClientCertificate) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = absl::StrCat(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      verify_certificate_hash: ")EOF",
                                                   TEST_SAN_URI_CERT_256_HASH, "\"");

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats("ssl.fail_verify_no_cert"));
}

TEST_P(SslSocketTest, FailedClientCertificateHashVerificationWrongClientCertificate) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = absl::StrCat(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      verify_certificate_hash: ")EOF",
                                                   TEST_SAN_URI_CERT_256_HASH, "\"");

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats("ssl.fail_verify_cert_hash"));
}

TEST_P(SslSocketTest, FailedClientCertificateHashVerificationNoCAWrongClientCertificate) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  const std::string server_ctx_yaml = absl::StrCat(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      verify_certificate_hash: ")EOF",
                                                   TEST_SAN_URI_CERT_256_HASH, "\"");

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(test_options.setExpectedServerStats("ssl.fail_verify_cert_hash"));
}

TEST_P(SslSocketTest, FailedClientCertificateHashVerificationWrongCA) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  const std::string server_ctx_yaml = absl::StrCat(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"
      verify_certificate_hash: ")EOF",
                                                   TEST_SAN_URI_CERT_256_HASH, "\"");

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY));
}

TEST_P(SslSocketTest, CertificatesWithPassword) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_key.pem"));
  server_cert->mutable_password()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_password.txt"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_hash(TEST_PASSWORD_PROTECTED_CERT_256_HASH);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_key.pem"));
  client_cert->mutable_password()->set_inline_string(TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_password.txt")));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_PASSWORD_PROTECTED_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, Pkcs12CertificatesWithPassword) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  server_cert->mutable_pkcs12()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_certkey.p12"));
  server_cert->mutable_password()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_password.txt"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_hash(TEST_PASSWORD_PROTECTED_CERT_256_HASH);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_pkcs12()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_certkey.p12"));
  client_cert->mutable_password()->set_inline_string(TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/password_protected_password.txt")));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_PASSWORD_PROTECTED_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, Pkcs12CertificatesWithoutPassword) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  server_cert->mutable_pkcs12()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/san_dns3_certkeychain.p12"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_hash(TEST_SAN_DNS3_CERT_256_HASH);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_pkcs12()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/san_dns3_certkeychain.p12"));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedServerCertDigest(TEST_SAN_DNS3_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, ClientCertificateSpkiVerification) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();

  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_SAN_DNS_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, ClientCertificateSpkiVerificationNoCA) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_SAN_DNS_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateSpkiVerificationNoClientCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_no_cert")
          .setExpectedTransportFailureReasonContains(
              SSL_SELECT("SSLV3_ALERT_HANDSHAKE_FAILURE", "ssl/tls alert handshake failure"))
          .setExpectedTls13TransportFailureReasonContains(
              SSL_SELECT("TLSV1_ALERT_CERTIFICATE_REQUIRED", "tlsv13 alert certificate required")));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateSpkiVerificationNoCANoClientCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_no_cert")
          .setExpectedTransportFailureReasonContains(
              SSL_SELECT("SSLV3_ALERT_HANDSHAKE_FAILURE", "ssl/tls alert handshake failure"))
          .setExpectedTls13TransportFailureReasonContains(
              SSL_SELECT("TLSV1_ALERT_CERTIFICATE_REQUIRED", "tlsv13 alert certificate required")));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateSpkiVerificationWrongClientCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_cert_hash")
          .setExpectedTransportFailureReasonContains("TLSV1.*_BAD_CERTIFICATE_HASH_VALUE"));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateSpkiVerificationNoCAWrongClientCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_cert_hash")
          .setExpectedTransportFailureReasonContains("TLSV1.*_BAD_CERTIFICATE_HASH_VALUE"));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateSpkiVerificationWrongCA) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedTransportFailureReasonContains("TLSV1_ALERT_UNKNOWN_CA"));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, ClientCertificateHashAndSpkiVerification) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_SAN_DNS_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, ClientCertificateHashAndSpkiVerificationNoCA) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_DNS_CERT_SPKI);
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedClientCertUri("spiffe://lyft.com/test-team")
                 .setExpectedServerCertDigest(TEST_SAN_DNS_CERT_256_HASH));

  // Works even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateHashAndSpkiVerificationNoClientCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_no_cert")
          .setExpectedTransportFailureReasonContains(
              SSL_SELECT("SSLV3_ALERT_HANDSHAKE_FAILURE", "ssl/tls alert handshake failure"))
          .setExpectedTls13TransportFailureReasonContains(
              SSL_SELECT("TLSV1_ALERT_CERTIFICATE_REQUIRED", "tlsv13 alert certificate required")));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateHashAndSpkiVerificationNoCANoClientCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_no_cert")
          .setExpectedTransportFailureReasonContains(
              SSL_SELECT("SSLV3_ALERT_HANDSHAKE_FAILURE", "ssl/tls alert handshake failure"))
          .setExpectedTls13TransportFailureReasonContains(
              SSL_SELECT("TLSV1_ALERT_CERTIFICATE_REQUIRED", "tlsv13 alert certificate required")));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateHashAndSpkiVerificationWrongClientCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_cert_hash")
          .setExpectedTransportFailureReasonContains("TLSV1.*_BAD_CERTIFICATE_HASH_VALUE"));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateHashAndSpkiVerificationNoCAWrongClientCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedServerStats("ssl.fail_verify_cert_hash")
          .setExpectedTransportFailureReasonContains("TLSV1.*_BAD_CERTIFICATE_HASH_VALUE"));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

TEST_P(SslSocketTest, FailedClientCertificateHashAndSpkiVerificationWrongCA) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();
  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"));
  server_validation_ctx->add_verify_certificate_hash(
      "0000000000000000000000000000000000000000000000000000000000000000");
  server_validation_ctx->add_verify_certificate_spki(TEST_SAN_URI_CERT_SPKI);
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  TestUtilOptionsV2 test_options(listener, client, false, version_);
  testUtilV2ClientCertRejected(
      test_options.setExpectedTransportFailureReasonContains("TLSV1_ALERT_UNKNOWN_CA"));

  // Fails even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2ClientCertRejected(test_options);
}

// Make sure that we do not flush code and do an immediate close if we have not completed the
// handshake.
TEST_P(SslSocketTest, FlushCloseDuringHandshake) {
  const std::string server_ctx_yaml = R"EOF(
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

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), tls_context);
  auto server_cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  Network::MockTcpListenerCallbacks callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      createListener(socket, callbacks, runtime_, listener_config, overload_state, *dispatcher_);

  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      Network::Test::createRawBufferSocket(), nullptr, nullptr);
  client_connection->connect();
  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    server_connection = dispatcher_->createServerConnection(
        std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
        stream_info_);
    server_connection->addConnectionCallbacks(server_connection_callbacks);
    Buffer::OwnedImpl data("hello");
    server_connection->write(data, false);
    server_connection->close(Network::ConnectionCloseType::FlushWrite);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that half-close is sent and received correctly
TEST_P(SslSocketTest, HalfClose) {
  const std::string server_ctx_yaml = R"EOF(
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

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      *ServerContextConfigImpl::create(server_tls_context, factory_context_, {}, false);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  Network::MockTcpListenerCallbacks listener_callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener = createListener(socket, listener_callbacks, runtime_,
                                                 listener_config, overload_state, *dispatcher_);
  std::shared_ptr<Network::MockReadFilter> server_read_filter(new Network::MockReadFilter());
  std::shared_ptr<Network::MockReadFilter> client_read_filter(new Network::MockReadFilter());

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Stats::TestUtil::TestStore client_stats_store;
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
  client_connection->enableHalfClose(true);
  client_connection->addReadFilter(client_read_filter);
  client_connection->connect();
  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  EXPECT_CALL(listener_callbacks, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection = dispatcher_->createServerConnection(
            std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
            stream_info_);
        server_connection->enableHalfClose(true);
        server_connection->addReadFilter(server_read_filter);
        server_connection->addConnectionCallbacks(server_connection_callbacks);
        Buffer::OwnedImpl data("hello");
        server_connection->write(data, true);
      });
  EXPECT_CALL(listener_callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(*server_read_filter, onNewConnection())
      .WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*client_read_filter, onNewConnection())
      .WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
  // With TLS 1.3, the client completes its handshake first, so it can read the data before the
  // close_notify alert arrives.
  EXPECT_CALL(*client_read_filter, onData(BufferString("hello"), false))
      .Times(testing::AtMost(1))
      .WillRepeatedly(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*client_read_filter, onData(BufferString("hello"), true))
      .WillOnce([&](Buffer::Instance&, bool) -> Network::FilterStatus {
        Buffer::OwnedImpl buffer("world");
        client_connection->write(buffer, true);
        return Network::FilterStatus::Continue;
      });
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  EXPECT_CALL(*server_read_filter, onData(BufferString("world"), true));
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_P(SslSocketTest, ShutdownWithCloseNotify) {
  const std::string server_ctx_yaml = R"EOF(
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

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      *ServerContextConfigImpl::create(server_tls_context, factory_context_, {}, false);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  Network::MockTcpListenerCallbacks listener_callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener = createListener(socket, listener_callbacks, runtime_,
                                                 listener_config, overload_state, *dispatcher_);
  std::shared_ptr<Network::MockReadFilter> server_read_filter(new Network::MockReadFilter());
  std::shared_ptr<Network::MockReadFilter> client_read_filter(new Network::MockReadFilter());

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Stats::TestUtil::TestStore client_stats_store;
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->enableHalfClose(true);
  client_connection->addReadFilter(client_read_filter);
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  EXPECT_CALL(listener_callbacks, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection = dispatcher_->createServerConnection(
            std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
            stream_info_);
        server_connection->enableHalfClose(true);
        server_connection->addReadFilter(server_read_filter);
        server_connection->addConnectionCallbacks(server_connection_callbacks);
      });
  EXPECT_CALL(listener_callbacks, recordConnectionsAcceptedOnSocketEvent(_));
  EXPECT_CALL(*server_read_filter, onNewConnection());
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        Buffer::OwnedImpl data("hello");
        server_connection->write(data, true);
        EXPECT_EQ(data.length(), 0);
      });

  EXPECT_CALL(*client_read_filter, onNewConnection())
      .WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
  // With TLS 1.3, the client completes its handshake first, so it can read the data before the
  // close_notify alert arrives.
  EXPECT_CALL(*client_read_filter, onData(BufferString("hello"), false))
      .Times(testing::AtMost(1))
      .WillRepeatedly(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*client_read_filter, onData(BufferString("hello"), true))
      .WillOnce([&](Buffer::Instance& read_buffer, bool) -> Network::FilterStatus {
        read_buffer.drain(read_buffer.length());
        client_connection->close(Network::ConnectionCloseType::NoFlush);
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(*server_read_filter, onData(_, true));

  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        server_connection->close(Network::ConnectionCloseType::NoFlush);
        dispatcher_->exit();
      });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_P(SslSocketTest, ShutdownWithoutCloseNotify) {
  const std::string server_ctx_yaml = R"EOF(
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

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      *ServerContextConfigImpl::create(server_tls_context, factory_context_, {}, false);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  Network::MockTcpListenerCallbacks listener_callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener = createListener(socket, listener_callbacks, runtime_,
                                                 listener_config, overload_state, *dispatcher_);
  std::shared_ptr<Network::MockReadFilter> server_read_filter(new Network::MockReadFilter());
  std::shared_ptr<Network::MockReadFilter> client_read_filter(new Network::MockReadFilter());

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Stats::TestUtil::TestStore client_stats_store;
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->enableHalfClose(true);
  client_connection->addReadFilter(client_read_filter);
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  EXPECT_CALL(listener_callbacks, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection = dispatcher_->createServerConnection(
            std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
            stream_info_);
        server_connection->enableHalfClose(true);
        server_connection->addReadFilter(server_read_filter);
        server_connection->addConnectionCallbacks(server_connection_callbacks);
      });
  EXPECT_CALL(listener_callbacks, recordConnectionsAcceptedOnSocketEvent(_));
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        Buffer::OwnedImpl data("hello");
        server_connection->write(data, false);
        EXPECT_EQ(data.length(), 0);
        // Calling close(FlushWrite) in onEvent() callback results in PostIoAction::Close,
        // after which the connection is closed without write ready event being delivered,
        // and with all outstanding data (here, "hello") being lost.
      });

  EXPECT_CALL(*client_read_filter, onNewConnection())
      .WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
  EXPECT_CALL(*client_read_filter, onData(BufferString("hello"), false))
      .WillOnce([&](Buffer::Instance& read_buffer, bool) -> Network::FilterStatus {
        read_buffer.drain(read_buffer.length());
        // Close without sending close_notify alert.
        const SslHandshakerImpl* ssl_socket =
            dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
        EXPECT_EQ(ssl_socket->state(), Ssl::SocketState::HandshakeComplete);
        SSL_set_quiet_shutdown(ssl_socket->ssl(), 1);
        client_connection->close(Network::ConnectionCloseType::FlushWrite);
        return Network::FilterStatus::StopIteration;
      });

  EXPECT_CALL(*server_read_filter, onNewConnection())
      .WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*server_read_filter, onData(BufferString(""), true))
      .WillOnce([&](Buffer::Instance&, bool) -> Network::FilterStatus {
        // Close without sending close_notify alert.
        const SslHandshakerImpl* ssl_socket =
            dynamic_cast<const SslHandshakerImpl*>(server_connection->ssl().get());
        EXPECT_EQ(ssl_socket->state(), Ssl::SocketState::HandshakeComplete);
        SSL_set_quiet_shutdown(ssl_socket->ssl(), 1);
        server_connection->close(Network::ConnectionCloseType::NoFlush);
        return Network::FilterStatus::StopIteration;
      });

  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_P(SslSocketTest, ClientAuthMultipleCAs) {
  const std::string server_ctx_yaml = R"EOF(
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

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      *ServerContextConfigImpl::create(server_tls_context, factory_context_, {}, false);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  Network::MockTcpListenerCallbacks callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      createListener(socket, callbacks, runtime_, listener_config, overload_state, *dispatcher_);

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Stats::TestUtil::TestStore client_stats_store;
  auto ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                            *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

  // Verify that server sent list with 2 acceptable client certificate CA names.
  const SslHandshakerImpl* ssl_socket =
      dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
  SSL_set_cert_cb(
      ssl_socket->ssl(),
      [](SSL* ssl, void*) -> int {
        STACK_OF(X509_NAME)* list = SSL_get_client_CA_list(ssl);
        EXPECT_NE(nullptr, list);
        EXPECT_EQ(2U, sk_X509_NAME_num(list));
        return 1;
      },
      nullptr);

  client_connection->connect();

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    server_connection = dispatcher_->createServerConnection(
        std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
        stream_info_);
    server_connection->addConnectionCallbacks(server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        server_connection->close(Network::ConnectionCloseType::NoFlush);
        client_connection->close(Network::ConnectionCloseType::NoFlush);
        dispatcher_->exit();
      });
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));

  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(1UL, server_stats_store.counter("ssl.handshake").value());
}

// Wire-level verification of `suppress_client_ca_list`. Drives a full mTLS
// handshake with the flag toggled on the server and peeks at the CA names the
// server actually advertised, by reading `SSL_get_client_CA_list` on the client
// from within the `SSL_set_cert_cb` callback (fired after the client parses
// CertificateRequest but before it sends its own Certificate).
//
// When `suppress` is true the server must advertise an empty CA list even
// though it still requires and verifies a client certificate; when false
// (default) the list must be non-empty.
void testSuppressClientCaListOnTheWire(
    bool suppress, Network::Address::IpVersion version, Event::Dispatcher& dispatcher,
    Runtime::Loader& runtime, StreamInfo::StreamInfo& stream_info,
    Server::Configuration::TransportSocketFactoryContext& factory_context,
    const std::function<Network::ListenerPtr(
        Network::SocketSharedPtr&&, Network::TcpListenerCallbacks&, Runtime::Loader&,
        const Network::ListenerConfig&, Server::ThreadLocalOverloadStateOptRef,
        Event::Dispatcher&)>& listener_factory) {
  const std::string server_ctx_yaml = fmt::format(R"EOF(
  require_client_certificate: true
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/ca_cert.pem"
      suppress_client_ca_list: {}
)EOF",
                                                  suppress ? "true" : "false");

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      *ServerContextConfigImpl::create(server_tls_context, factory_context, {}, false);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version));
  Network::MockTcpListenerCallbacks callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      listener_factory(socket, callbacks, runtime, listener_config, overload_state, dispatcher);

  // Client presents a cert signed by `ca_cert.pem`, required by the server.
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context);
  Stats::TestUtil::TestStore client_stats_store;
  auto ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                            *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher.createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

  // Peek at the advertised CA list once CertificateRequest has been parsed.
  // `observed_list_size` has:
  //   -1 = callback never fired (test will fail the EXPECT_GE below),
  //    0 = either `SSL_get_client_CA_list` returned nullptr or an empty stack,
  //  N>0 = server advertised N CA names.
  int observed_list_size = -1;
  const SslHandshakerImpl* ssl_socket =
      dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
  SSL_set_cert_cb(
      ssl_socket->ssl(),
      [](SSL* ssl, void* arg) -> int {
        int* out = static_cast<int*>(arg);
        STACK_OF(X509_NAME)* list = SSL_get_client_CA_list(ssl);
        *out = (list == nullptr) ? 0 : sk_X509_NAME_num(list);
        return 1;
      },
      &observed_list_size);

  client_connection->connect();

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  EXPECT_CALL(callbacks, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& accepted) -> void {
        server_connection = dispatcher.createServerConnection(
            std::move(accepted), server_ssl_socket_factory->createDownstreamTransportSocket(),
            stream_info);
        server_connection->addConnectionCallbacks(server_connection_callbacks);
      });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        server_connection->close(Network::ConnectionCloseType::NoFlush);
        client_connection->close(Network::ConnectionCloseType::NoFlush);
        dispatcher.exit();
      });
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));

  dispatcher.run(Event::Dispatcher::RunType::Block);

  // Sanity: mTLS handshake completed successfully.
  EXPECT_EQ(1UL, server_stats_store.counter("ssl.handshake").value());

  // The cert_cb runs when the client needs to emit its Certificate, i.e. after
  // it has parsed the server's CertificateRequest, so the observation must
  // have been recorded.
  ASSERT_GE(observed_list_size, 0) << "SSL_set_cert_cb callback was not invoked";
  if (suppress) {
    EXPECT_EQ(0, observed_list_size)
        << "Server must not advertise trusted CA DNs when suppress_client_ca_list is true";
  } else {
    EXPECT_GT(observed_list_size, 0)
        << "Server must advertise trusted CA DNs when suppress_client_ca_list is false";
  }
}

TEST_P(SslSocketTest, SuppressClientCaListOnTheWireEnabled) {
  testSuppressClientCaListOnTheWire(
      /*suppress=*/true, version_, *dispatcher_, runtime_, stream_info_, factory_context_,
      [this](Network::SocketSharedPtr&& socket, Network::TcpListenerCallbacks& cb,
             Runtime::Loader& runtime, const Network::ListenerConfig& listener_config,
             Server::ThreadLocalOverloadStateOptRef overload_state, Event::Dispatcher& dispatcher) {
        return createListener(std::move(socket), cb, runtime, listener_config, overload_state,
                              dispatcher);
      });
}

TEST_P(SslSocketTest, SuppressClientCaListOnTheWireDisabled) {
  testSuppressClientCaListOnTheWire(
      /*suppress=*/false, version_, *dispatcher_, runtime_, stream_info_, factory_context_,
      [this](Network::SocketSharedPtr&& socket, Network::TcpListenerCallbacks& cb,
             Runtime::Loader& runtime, const Network::ListenerConfig& listener_config,
             Server::ThreadLocalOverloadStateOptRef overload_state, Event::Dispatcher& dispatcher) {
        return createListener(std::move(socket), cb, runtime, listener_config, overload_state,
                              dispatcher);
      });
}

namespace {

// Sums the ssl.certificate.<cert_name>.selected counters.
uint64_t certificateSelections(Stats::TestUtil::TestStore& store) {
  uint64_t sum = 0;
  for (const Stats::CounterSharedPtr& counter : store.counters()) {
    const std::string name = counter->name();
    if (absl::StartsWith(name, "ssl.certificate.") && absl::EndsWith(name, ".selected")) {
      sum += counter->value();
    }
  }
  return sum;
}

// Test connecting with a client to server1, then trying to reuse the session on server2
void testTicketSessionResumptionWithTlsVersion(
    const std::string& server_ctx_yaml1, const std::vector<std::string>& server_names1,
    const std::string& server_ctx_yaml2, const std::vector<std::string>& server_names2,
    const std::string& client_ctx_yaml, bool expect_reuse,
    const Network::Address::IpVersion ip_version, const uint32_t expected_lifetime_hint,
    const std::string& expected_sni, TlsParameters::TlsProtocol client_tls_version) {
  Event::SimulatedTimeSystem time_system;
  NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);

  Stats::TestUtil::TestStore server_stats_store;
  Api::ApiPtr server_api = Api::createApiForTest(server_stats_store, time_system);
  NiceMock<Runtime::MockLoader> runtime;
  ON_CALL(transport_socket_factory_context.server_context_, api())
      .WillByDefault(ReturnRef(*server_api));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context1;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml1), server_tls_context1);
  auto server_cfg1 = *ServerContextConfigImpl::create(
      server_tls_context1, transport_socket_factory_context, server_names1, false);

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context2;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml2), server_tls_context2);
  auto server_cfg2 = *ServerContextConfigImpl::create(
      server_tls_context2, transport_socket_factory_context, server_names2, false);
  auto server_ssl_socket_factory1 = *ServerSslSocketFactory::create(
      std::move(server_cfg1), manager, *server_stats_store.rootScope());
  auto server_ssl_socket_factory2 = *ServerSslSocketFactory::create(
      std::move(server_cfg2), manager, *server_stats_store.rootScope());

  auto socket1 = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(ip_version));
  auto socket2 = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(ip_version));
  NiceMock<Network::MockTcpListenerCallbacks> callbacks;
  Event::DispatcherPtr dispatcher(server_api->allocateDispatcher("test_thread"));
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener1 =
      createListener(socket1, callbacks, runtime, listener_config, overload_state,
                     server_api->randomGenerator(), *dispatcher);
  Network::ListenerPtr listener2 =
      createListener(socket2, callbacks, runtime, listener_config, overload_state,
                     server_api->randomGenerator(), *dispatcher);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_tls_context);
  auto* client_tls_params = client_tls_context.mutable_common_tls_context()->mutable_tls_params();
  client_tls_params->set_tls_minimum_protocol_version(client_tls_version);
  client_tls_params->set_tls_maximum_protocol_version(client_tls_version);

  Stats::TestUtil::TestStore client_stats_store;
  Api::ApiPtr client_api = Api::createApiForTest(client_stats_store, time_system);
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*client_api));

  auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
  auto ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                            *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher->createClientConnection(
      socket1->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  SSL_SESSION* ssl_session = nullptr;
  Network::ConnectionPtr server_connection;
  NiceMock<Network::MockConnectionCallbacks> first_server_connection_callbacks;
  StreamInfo::StreamInfoImpl stream_info(time_system, nullptr,
                                         StreamInfo::FilterState::LifeSpan::Connection);
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    Network::DownstreamTransportSocketFactory& tsf =
        socket->connectionInfoProvider().localAddress() ==
                socket1->connectionInfoProvider().localAddress()
            ? *server_ssl_socket_factory1
            : *server_ssl_socket_factory2;
    server_connection = dispatcher->createServerConnection(
        std::move(socket), tsf.createDownstreamTransportSocket(), stream_info);
    server_connection->addConnectionCallbacks(first_server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  auto check_session = [&]() {
    ASSERT_NE(nullptr, ssl_session);
    EXPECT_TRUE(SSL_SESSION_is_resumable(ssl_session));
    if (expected_lifetime_hint) {
      auto lifetime_hint = SSL_SESSION_get_ticket_lifetime_hint(ssl_session);
      EXPECT_TRUE(lifetime_hint <= expected_lifetime_hint);
    }
  };

  size_t first_connect_count = 0;
  auto close_from_server = [&]() {
    if (++first_connect_count == 2) {
      server_connection->close(Network::ConnectionCloseType::NoFlush);
    }
  };

  if (client_tls_version == TlsParameters::TLSv1_3) {
    // With TLS 1.3, the server sends session tickets after the handshake, and the client stores
    // them in its session cache. Close the connection from the server once both sides are
    // connected, so that the client reads the tickets before it sees the close.
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { close_from_server(); });
    EXPECT_CALL(first_server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { close_from_server(); });
    EXPECT_CALL(first_server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void {
          ssl_session = ClientContextImplPeer::cachedSession(
              *ClientContextImplPeer::getClientContextImpl(*ssl_socket_factory),
              client_tls_context.sni());
          if (ssl_session != nullptr) {
            SSL_SESSION_up_ref(ssl_session);
          }
          check_session();
          dispatcher->exit();
        });
  } else {
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void {
          const SslHandshakerImpl* ssl_socket =
              dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
          ssl_session = SSL_get1_session(ssl_socket->ssl());
          check_session();
          client_connection->close(Network::ConnectionCloseType::NoFlush);
          server_connection->close(Network::ConnectionCloseType::NoFlush);
          dispatcher->exit();
        });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  }

  dispatcher->run(Event::Dispatcher::RunType::Block);
  ASSERT_NE(nullptr, ssl_session);

  EXPECT_EQ(0UL, server_stats_store.counter("ssl.session_reused").value());
  EXPECT_EQ(0UL, client_stats_store.counter("ssl.session_reused").value());
  EXPECT_EQ(1UL, certificateSelections(server_stats_store));
  EXPECT_EQ(0UL, certificateSelections(client_stats_store));
  const auto local_sigalgs = [&server_stats_store]() {
    uint64_t count = 0;
    for (const Stats::CounterSharedPtr& counter : server_stats_store.counters()) {
      if (absl::StartsWith(counter->name(), "ssl.local_sigalgs.")) {
        count += counter->value();
      }
    }
    return count;
  };
  EXPECT_EQ(1UL, local_sigalgs());

  client_connection = dispatcher->createClientConnection(
      socket2->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  const SslHandshakerImpl* ssl_socket =
      dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
  SSL_set_session(ssl_socket->ssl(), ssl_session);
  SSL_SESSION_free(ssl_session);

  client_connection->connect();

  Network::MockConnectionCallbacks server_connection_callbacks;
  StreamInfo::StreamInfoImpl stream_info2(time_system, nullptr,
                                          StreamInfo::FilterState::LifeSpan::Connection);
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    Network::DownstreamTransportSocketFactory& tsf =
        socket->connectionInfoProvider().localAddress() ==
                socket1->connectionInfoProvider().localAddress()
            ? *server_ssl_socket_factory1
            : *server_ssl_socket_factory2;
    server_connection = dispatcher->createServerConnection(
        std::move(socket), tsf.createDownstreamTransportSocket(), stream_info2);
    server_connection->addConnectionCallbacks(server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  // Different tests have different order of whether client or server gets Connected event
  // first, so always wait until both have happened.
  size_t connect_count = 0;
  auto connect_second_time = [&connect_count, &dispatcher, &server_connection, &client_connection,
                              expect_reuse, &expected_sni, client_tls_version]() {
    connect_count++;
    if (connect_count == 2) {
      if (client_tls_version == TlsParameters::TLSv1_3) {
        // TLS 1.3 has no session ID with BoringSSL, even when the session is resumed. OpenSSL
        // creates one for the server's session when it sends a ticket.
        EXPECT_EQ(SSL_SELECT(true, false), server_connection->ssl()->sessionId().empty());
      } else if (expect_reuse) {
        EXPECT_NE(EMPTY_STRING, server_connection->ssl()->sessionId());
        EXPECT_EQ(server_connection->ssl()->sessionId(), client_connection->ssl()->sessionId());
      } else {
        EXPECT_EQ(EMPTY_STRING, server_connection->ssl()->sessionId());
      }
      // On a resumed connection the server must still be able to retrieve the SNI from the
      // ClientHello. This depends on `SSL_get_servername()` returning the requested name for
      // resumed sessions (see https://github.com/envoyproxy/envoy/pull/47297).
      if (expect_reuse && !expected_sni.empty()) {
        EXPECT_EQ(expected_sni, server_connection->ssl()->sni());
      }
      client_connection->close(Network::ConnectionCloseType::NoFlush);
      server_connection->close(Network::ConnectionCloseType::NoFlush);
      dispatcher->exit();
    }
  };

  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));

  dispatcher->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(expect_reuse ? 1UL : 0UL, server_stats_store.counter("ssl.session_reused").value());
  EXPECT_EQ(expect_reuse ? 1UL : 0UL, client_stats_store.counter("ssl.session_reused").value());
  // A resumption also selects a certificate, although it presents none.
  EXPECT_EQ(2UL, certificateSelections(server_stats_store));
  EXPECT_EQ(0UL, certificateSelections(client_stats_store));
  EXPECT_EQ(expect_reuse ? 1UL : 2UL, local_sigalgs());
}

// Runs testTicketSessionResumptionWithTlsVersion() with TLS 1.2, and also with TLS 1.3 when both
// servers support it.
void testTicketSessionResumption(const std::string& server_ctx_yaml1,
                                 const std::vector<std::string>& server_names1,
                                 const std::string& server_ctx_yaml2,
                                 const std::vector<std::string>& server_names2,
                                 const std::string& client_ctx_yaml, bool expect_reuse,
                                 const Network::Address::IpVersion ip_version,
                                 const uint32_t expected_lifetime_hint = 0,
                                 const std::string& expected_sni = "") {
  bool servers_support_tls13 = true;
  for (const std::string& server_ctx_yaml : {server_ctx_yaml1, server_ctx_yaml2}) {
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
    const auto max_version =
        server_tls_context.common_tls_context().tls_params().tls_maximum_protocol_version();
    if (max_version != TlsParameters::TLS_AUTO && max_version != TlsParameters::TLSv1_3) {
      servers_support_tls13 = false;
    }
  }

  for (const auto tls_version : {TlsParameters::TLSv1_2, TlsParameters::TLSv1_3}) {
    if (tls_version == TlsParameters::TLSv1_3 && !servers_support_tls13) {
      continue;
    }
    SCOPED_TRACE(TlsParameters::TlsProtocol_Name(tls_version));
    testTicketSessionResumptionWithTlsVersion(
        server_ctx_yaml1, server_names1, server_ctx_yaml2, server_names2, client_ctx_yaml,
        expect_reuse, ip_version, expected_lifetime_hint, expected_sni, tls_version);
  }
}

void testSupportForSessionResumption(const std::string& server_ctx_yaml,
                                     const std::string& client_ctx_yaml, bool expect_stateless,
                                     bool expect_stateful,
                                     const Network::Address::IpVersion ip_version) {
  Event::SimulatedTimeSystem time_system;
  NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);

  Stats::IsolatedStoreImpl server_stats_store(server_factory_context.serverScope().symbolTable());
  Api::ApiPtr server_api = Api::createApiForTest(server_stats_store, time_system);
  NiceMock<Runtime::MockLoader> runtime;
  ON_CALL(transport_socket_factory_context.server_context_, api())
      .WillByDefault(ReturnRef(*server_api));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg = *ServerContextConfigImpl::create(server_tls_context,
                                                     transport_socket_factory_context, {}, false);

  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());
  auto tcp_socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(ip_version));
  NiceMock<Network::MockTcpListenerCallbacks> callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Event::DispatcherPtr dispatcher(server_api->allocateDispatcher("test_thread"));
  Network::ListenerPtr listener =
      createListener(tcp_socket, callbacks, runtime, listener_config, overload_state,
                     server_api->randomGenerator(), *dispatcher);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_tls_context);

  Stats::IsolatedStoreImpl client_stats_store(server_factory_context.serverScope().symbolTable());
  Api::ApiPtr client_api = Api::createApiForTest(client_stats_store, time_system);
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*client_api));

  auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
  auto ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                            *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher->createClientConnection(
      tcp_socket->connectionInfoProvider().localAddress(),
      Network::Address::InstanceConstSharedPtr(),
      ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  StreamInfo::StreamInfoImpl stream_info(time_system, nullptr,
                                         StreamInfo::FilterState::LifeSpan::Connection);
  Network::ConnectionPtr server_connection;
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    server_connection = dispatcher->createServerConnection(
        std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
        stream_info);

    const SslHandshakerImpl* ssl_socket =
        dynamic_cast<const SslHandshakerImpl*>(server_connection->ssl().get());
    SSL* server_ssl_socket = ssl_socket->ssl();
    SSL_CTX* server_ssl_context = SSL_get_SSL_CTX(server_ssl_socket);
    if (expect_stateless) {
      EXPECT_EQ(0, (SSL_CTX_get_options(server_ssl_context) & SSL_OP_NO_TICKET));
    } else {
      EXPECT_EQ(SSL_OP_NO_TICKET, (SSL_CTX_get_options(server_ssl_context) & SSL_OP_NO_TICKET));
    }
    if (expect_stateful) {
      EXPECT_EQ(SSL_SESS_CACHE_SERVER,
                (SSL_CTX_get_session_cache_mode(server_ssl_context) & SSL_SESS_CACHE_SERVER));
    } else {
      EXPECT_EQ(SSL_SESS_CACHE_OFF, SSL_CTX_get_session_cache_mode(server_ssl_context));
    }
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        client_connection->close(Network::ConnectionCloseType::NoFlush);
        server_connection->close(Network::ConnectionCloseType::NoFlush);
        dispatcher->exit();
      });

  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  dispatcher->run(Event::Dispatcher::RunType::Block);
}

} // namespace

TEST_P(SslSocketTest, TicketSessionResumption) {
  const std::string server_ctx_yaml = R"EOF(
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

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml, {}, server_ctx_yaml, {}, client_ctx_yaml, true,
                              version_);
}

// Validates that when a session is resumed, the server can still read the SNI from the
// connection. Retrieving the SNI relies on `SSL_get_servername()` returning the requested
// server name for resumed sessions, which must hold for both BoringSSL and the OpenSSL
// compatibility layer (see https://github.com/envoyproxy/envoy/pull/47297).
TEST_P(SslSocketTest, TicketSessionResumptionWithSni) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::vector<std::string> server_names = {"server1.example.com"};

  const std::string client_ctx_yaml = R"EOF(
    sni: "server1.example.com"
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml, server_names, server_ctx_yaml, server_names,
                              client_ctx_yaml, true, version_, 0, "server1.example.com");
}

TEST_P(SslSocketTest, TicketSessionResumptionCustomTimeout) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_0
      tls_maximum_protocol_version: TLSv1_2
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
  session_timeout: 2307s
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml, {}, server_ctx_yaml, {}, client_ctx_yaml, true,
                              version_, 2307);
}

TEST_P(SslSocketTest, TicketSessionResumptionWithClientCA) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  testTicketSessionResumption(server_ctx_yaml, {}, server_ctx_yaml, {}, client_ctx_yaml, true,
                              version_);
}

TEST_P(SslSocketTest, TicketSessionResumptionRotateKey) {
  const std::string server_ctx_yaml1 = R"EOF(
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

  const std::string server_ctx_yaml2 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_b"
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, true,
                              version_);
}

TEST_P(SslSocketTest, TicketSessionResumptionWrongKey) {
  const std::string server_ctx_yaml1 = R"EOF(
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

  const std::string server_ctx_yaml2 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_b"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, false,
                              version_);
}

// Sessions cannot be resumed even though the server certificates are the same,
// because of the different SNI requirements.
TEST_P(SslSocketTest, TicketSessionResumptionDifferentServerNames) {
  const std::string server_ctx_yaml1 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string server_ctx_yaml2 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  std::vector<std::string> server_names1 = {"server1.example.com"};

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml1, server_names1, server_ctx_yaml2, {},
                              client_ctx_yaml, false, version_);
}

// Sessions cannot be resumed even though the server certificates are the same,
// because of the different `verify_certificate_hash` settings.
TEST_P(SslSocketTest, TicketSessionResumptionDifferentVerifyCertHash) {
  const std::string server_ctx_yaml1 = absl::StrCat(R"EOF(
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      verify_certificate_hash:
        - ")EOF",
                                                    TEST_SAN_URI_CERT_256_HASH, "\"");

  const std::string server_ctx_yaml2 = absl::StrCat(R"EOF(
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      verify_certificate_hash:
        - "0000000000000000000000000000000000000000000000000000000000000000"
        - ")EOF",
                                                    TEST_SAN_URI_CERT_256_HASH, "\"");

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml1, {}, client_ctx_yaml, true,
                              version_);
  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, false,
                              version_);
}

// Sessions cannot be resumed even though the server certificates are the same,
// because of the different `verify_certificate_spki` settings.
TEST_P(SslSocketTest, TicketSessionResumptionDifferentVerifyCertSpki) {
  const std::string server_ctx_yaml1 = absl::StrCat(R"EOF(
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      verify_certificate_spki:
        - ")EOF",
                                                    TEST_SAN_URI_CERT_SPKI, "\"");

  const std::string server_ctx_yaml2 = absl::StrCat(R"EOF(
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      verify_certificate_spki:
        - "NvqYIYSbgK2vCJpQhObf77vv+bQWtc5ek5RIOwPiC9A="
        - ")EOF",
                                                    TEST_SAN_URI_CERT_SPKI, "\"");

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml1, {}, client_ctx_yaml, true,
                              version_);
  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, false,
                              version_);
}

// Sessions cannot be resumed even though the server certificates are the same,
// because of the different `match_subject_alt_names` settings.
TEST_P(SslSocketTest, TicketSessionResumptionDifferentMatchSAN) {
  const std::string server_ctx_yaml1 = R"EOF(
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      match_subject_alt_names:
        - exact: "spiffe://lyft.com/test-team"
)EOF";

  const std::string server_ctx_yaml2 = R"EOF(
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      match_subject_alt_names:
        - prefix: "spiffe://lyft.com/test-team"
")EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml1, {}, client_ctx_yaml, true,
                              version_);
  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, false,
                              version_);
}

// Sessions can be resumed because the server certificates are different but the CN/SANs and
// issuer are identical
TEST_P(SslSocketTest, TicketSessionResumptionDifferentServerCert) {
  const std::string server_ctx_yaml1 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string server_ctx_yaml2 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns2_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, true,
                              version_);
}

// Sessions cannot be resumed because the server certificates are different, CN/SANs are identical,
// but the issuer is different.
TEST_P(SslSocketTest, TicketSessionResumptionDifferentServerCertIntermediateCA) {
  const std::string server_ctx_yaml1 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string server_ctx_yaml2 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, false,
                              version_);
}

// Sessions cannot be resumed because the server certificates are different and the SANs
// are not identical
TEST_P(SslSocketTest, TicketSessionResumptionDifferentServerCertDifferentSAN) {
  const std::string server_ctx_yaml1 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string server_ctx_yaml2 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_multiple_dns_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, false,
                              version_);
}

// Returns the config of a server that issues session tickets with ticket_key_a, with the
// certificate and the key of the given name in the test data.
std::string sessionTicketServerCtxYaml(absl::string_view certificate_name) {
  return fmt::format(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/{0}_cert.pem"
      private_key:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/{0}_key.pem"
  session_ticket_keys:
    keys:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/ticket_key_a"
)EOF",
                     certificate_name);
}

// Runs testTicketSessionResumption() for two servers whose names differ but concatenate to the
// same bytes. Sessions resume across them only when the runtime guard is disabled, which leaves
// the type and the length of each name out of the session context ID.
void testTicketSessionResumptionAcrossConcatenatedNames(
    const std::string& server_ctx_yaml1, const std::vector<std::string>& server_names1,
    const std::string& server_ctx_yaml2, const std::vector<std::string>& server_names2,
    const Network::Address::IpVersion ip_version) {
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";
  {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.unambiguous_tls_session_context_id", "false"}});
    testTicketSessionResumption(server_ctx_yaml1, server_names1, server_ctx_yaml2, server_names2,
                                client_ctx_yaml, /*expect_reuse=*/true, ip_version);
  }
  testTicketSessionResumption(server_ctx_yaml1, server_names1, server_ctx_yaml2, server_names2,
                              client_ctx_yaml, /*expect_reuse=*/false, ip_version);
}

// Sessions cannot be resumed because the SANs of the server certificates are different, even
// though the two SANs of one certificate concatenate to the SAN of the other.
TEST_P(SslSocketTest, TicketSessionResumptionDifferentServerCertConcatenatedSans) {
  testTicketSessionResumptionAcrossConcatenatedNames(
      sessionTicketServerCtxYaml("san_multiple_dns"), {},
      sessionTicketServerCtxYaml("san_concatenated_dns"), {}, version_);
}

// Sessions cannot be resumed because the SAN of one server certificate is a DNS SAN, while the SAN
// of the other is a URI SAN with the same name.
TEST_P(SslSocketTest, TicketSessionResumptionDifferentServerCertSanType) {
  testTicketSessionResumptionAcrossConcatenatedNames(
      sessionTicketServerCtxYaml("san_dns"), {},
      sessionTicketServerCtxYaml("san_uri_with_dns_name"), {}, version_);
}

// Sessions cannot be resumed because the server names are different, even though the two server
// names of one server concatenate to the server name of the other.
TEST_P(SslSocketTest, TicketSessionResumptionConcatenatedServerNames) {
  const std::string server_ctx_yaml = sessionTicketServerCtxYaml("san_dns");
  testTicketSessionResumptionAcrossConcatenatedNames(
      server_ctx_yaml, {"server1.example.com", "server2.example.com"}, server_ctx_yaml,
      {"server1.example.comserver2.example.com"}, version_);
}

TEST_P(SslSocketTest, SessionResumptionDisabled) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  disable_stateless_session_resumption: true
  disable_stateful_session_resumption: true
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testSupportForSessionResumption(server_ctx_yaml, client_ctx_yaml, false, false, version_);
}

TEST_P(SslSocketTest, StatelessSessionResumptionDisabled) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  disable_stateless_session_resumption: true
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testSupportForSessionResumption(server_ctx_yaml, client_ctx_yaml, false, true, version_);
}

TEST_P(SslSocketTest, StatefulSessionResumptionDisabled) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  disable_stateful_session_resumption: true
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testSupportForSessionResumption(server_ctx_yaml, client_ctx_yaml, true, false, version_);
}

TEST_P(SslSocketTest, SessionResumptionEnabledExplicitly) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
  disable_stateless_session_resumption: false
  disable_stateful_session_resumption: false
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testSupportForSessionResumption(server_ctx_yaml, client_ctx_yaml, true, true, version_);
}

TEST_P(SslSocketTest, SessionResumptionEnabledByDefault) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testSupportForSessionResumption(server_ctx_yaml, client_ctx_yaml, true, true, version_);
}

// Test that if two listeners use the same cert and session ticket key, but
// different client CA, that sessions cannot be resumed.
TEST_P(SslSocketTest, ClientAuthCrossListenerSessionResumption) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
)EOF";

  const std::string server2_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"
  require_client_certificate: true
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  for (const auto tls_version : {TlsParameters::TLSv1_2, TlsParameters::TLSv1_3}) {
    SCOPED_TRACE(TlsParameters::TlsProtocol_Name(tls_version));
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context1;
    TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), tls_context1);
    auto server_cfg = *ServerContextConfigImpl::create(tls_context1, factory_context_, {}, false);
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context2;
    TestUtility::loadFromYaml(TestEnvironment::substitute(server2_ctx_yaml), tls_context2);
    auto server2_cfg = *ServerContextConfigImpl::create(tls_context2, factory_context_, {}, false);
    NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
    ContextManagerImpl manager(server_factory_context);
    Stats::TestUtil::TestStore server_stats_store;
    auto server_ssl_socket_factory = *ServerSslSocketFactory::create(
        std::move(server_cfg), manager, *server_stats_store.rootScope());
    auto server2_ssl_socket_factory = *ServerSslSocketFactory::create(
        std::move(server2_cfg), manager, *server_stats_store.rootScope());

    auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
        Network::Test::getCanonicalLoopbackAddress(version_));
    auto socket2 = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
        Network::Test::getCanonicalLoopbackAddress(version_));
    Network::MockTcpListenerCallbacks callbacks;
    NiceMock<Network::MockListenerConfig> listener_config;
    Server::ThreadLocalOverloadStateOptRef overload_state;
    Network::ListenerPtr listener =
        createListener(socket, callbacks, runtime_, listener_config, overload_state, *dispatcher_);
    Network::ListenerPtr listener2 =
        createListener(socket2, callbacks, runtime_, listener_config, overload_state, *dispatcher_);

    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
    tls_context.mutable_common_tls_context()
        ->mutable_tls_params()
        ->set_tls_minimum_protocol_version(tls_version);
    tls_context.mutable_common_tls_context()
        ->mutable_tls_params()
        ->set_tls_maximum_protocol_version(tls_version);

    auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
    Stats::TestUtil::TestStore client_stats_store;
    auto ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                              *client_stats_store.rootScope());
    Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
        socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
        ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

    Network::MockConnectionCallbacks client_connection_callbacks;
    client_connection->addConnectionCallbacks(client_connection_callbacks);
    client_connection->connect();

    SSL_SESSION* ssl_session = nullptr;
    Network::ConnectionPtr server_connection;
    Network::MockConnectionCallbacks server_connection_callbacks;
    EXPECT_CALL(callbacks, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& accepted_socket) -> void {
          Network::DownstreamTransportSocketFactory& tsf =
              accepted_socket->connectionInfoProvider().localAddress() ==
                      socket->connectionInfoProvider().localAddress()
                  ? *server_ssl_socket_factory
                  : *server2_ssl_socket_factory;
          server_connection = dispatcher_->createServerConnection(
              std::move(accepted_socket), tsf.createDownstreamTransportSocket(), stream_info_);
          server_connection->addConnectionCallbacks(server_connection_callbacks);
        });
    EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

    size_t connect_count = 0;
    auto close_from_server = [&]() {
      if (++connect_count == 2) {
        server_connection->close(Network::ConnectionCloseType::NoFlush);
      }
    };

    if (tls_version == TlsParameters::TLSv1_3) {
      // With TLS 1.3, the server sends session tickets after the handshake, and the client stores
      // them in its session cache. Close the connection from the server once both sides are
      // connected, so that the client reads the tickets before it sees the close.
      EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
          .WillOnce([&](Network::ConnectionEvent) -> void { close_from_server(); });
      EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
          .WillOnce([&](Network::ConnectionEvent) -> void { close_from_server(); });
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
          .WillOnce([&](Network::ConnectionEvent) -> void {
            ssl_session = ClientContextImplPeer::cachedSession(
                *ClientContextImplPeer::getClientContextImpl(*ssl_socket_factory),
                tls_context.sni());
            if (ssl_session != nullptr) {
              SSL_SESSION_up_ref(ssl_session);
              EXPECT_TRUE(SSL_SESSION_is_resumable(ssl_session));
            }
            dispatcher_->exit();
          });
    } else {
      EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
      EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
          .WillOnce([&](Network::ConnectionEvent) -> void {
            const SslHandshakerImpl* ssl_socket =
                dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
            ssl_session = SSL_get1_session(ssl_socket->ssl());
            EXPECT_TRUE(SSL_SESSION_is_resumable(ssl_session));
            server_connection->close(Network::ConnectionCloseType::NoFlush);
            client_connection->close(Network::ConnectionCloseType::NoFlush);
            dispatcher_->exit();
          });
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
    }

    dispatcher_->run(Event::Dispatcher::RunType::Block);
    ASSERT_NE(nullptr, ssl_session);

    EXPECT_EQ(1UL, server_stats_store.counter("ssl.handshake").value());
    EXPECT_EQ(1UL, client_stats_store.counter("ssl.handshake").value());

    client_connection = dispatcher_->createClientConnection(
        socket2->connectionInfoProvider().localAddress(),
        Network::Address::InstanceConstSharedPtr(),
        ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
    client_connection->addConnectionCallbacks(client_connection_callbacks);
    const SslHandshakerImpl* ssl_socket =
        dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
    SSL_set_session(ssl_socket->ssl(), ssl_session);
    SSL_SESSION_free(ssl_session);

    client_connection->connect();

    EXPECT_CALL(callbacks, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& accepted_socket) -> void {
          Network::DownstreamTransportSocketFactory& tsf =
              accepted_socket->connectionInfoProvider().localAddress() ==
                      socket->connectionInfoProvider().localAddress()
                  ? *server_ssl_socket_factory
                  : *server2_ssl_socket_factory;
          server_connection = dispatcher_->createServerConnection(
              std::move(accepted_socket), tsf.createDownstreamTransportSocket(), stream_info_);
          server_connection->addConnectionCallbacks(server_connection_callbacks);
        });
    EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));
    // The second server doesn't resume the session and rejects the client certificate. With TLS
    // 1.3, the client completes its handshake before the server validates the client certificate.
    if (tls_version == TlsParameters::TLSv1_3) {
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
    }
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose));
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });

    dispatcher_->run(Event::Dispatcher::RunType::Block);

    // With TLS 1.3, closing the connected client calls SSL_shutdown(). OpenSSL fails that call
    // after the fatal alert, counting a second error.
    EXPECT_EQ(tls_version == TlsParameters::TLSv1_3 ? SSL_SELECT(1UL, 2UL) : 1UL,
              client_stats_store.counter("ssl.connection_error").value());
    EXPECT_EQ(0UL, server_stats_store.counter("ssl.session_reused").value());
    EXPECT_EQ(0UL, client_stats_store.counter("ssl.session_reused").value());
  }
}

// Sessions cannot be resumed even though the server certificates are the same, because of the
// different `require_client_certificate` settings.
TEST_P(SslSocketTest, TicketSessionResumptionDifferentRequireClientCertificate) {
  const std::string server_ctx_yaml1 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: false
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string server_ctx_yaml2 = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml1, {}, client_ctx_yaml, true,
                              version_);
  testTicketSessionResumption(server_ctx_yaml1, {}, server_ctx_yaml2, {}, client_ctx_yaml, false,
                              version_);
}

// A session established without a client certificate, while one is optional, cannot be resumed
// once a client certificate is required. The full handshake then fails because the client has no
// certificate.
TEST_P(SslSocketTest, TicketSessionResumptionWithoutClientCertificateAfterRequired) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: false
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string server2_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
  require_client_certificate: true
  session_ticket_keys:
    keys:
      filename: "{{ test_rundir }}/test/common/tls/test_data/ticket_key_a"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
)EOF";

  // Without a change to `require_client_certificate`, the session is resumed.
  testTicketSessionResumption(server_ctx_yaml, {}, server_ctx_yaml, {}, client_ctx_yaml, true,
                              version_);

  for (const auto tls_version : {TlsParameters::TLSv1_2, TlsParameters::TLSv1_3}) {
    SCOPED_TRACE(TlsParameters::TlsProtocol_Name(tls_version));
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context1;
    TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), tls_context1);
    auto server_cfg = *ServerContextConfigImpl::create(tls_context1, factory_context_, {}, false);
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context2;
    TestUtility::loadFromYaml(TestEnvironment::substitute(server2_ctx_yaml), tls_context2);
    auto server2_cfg = *ServerContextConfigImpl::create(tls_context2, factory_context_, {}, false);
    NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
    ContextManagerImpl manager(server_factory_context);
    Stats::TestUtil::TestStore server_stats_store;
    auto server_ssl_socket_factory = *ServerSslSocketFactory::create(
        std::move(server_cfg), manager, *server_stats_store.rootScope());
    auto server2_ssl_socket_factory = *ServerSslSocketFactory::create(
        std::move(server2_cfg), manager, *server_stats_store.rootScope());

    auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
        Network::Test::getCanonicalLoopbackAddress(version_));
    auto socket2 = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
        Network::Test::getCanonicalLoopbackAddress(version_));
    Network::MockTcpListenerCallbacks callbacks;
    NiceMock<Network::MockListenerConfig> listener_config;
    Server::ThreadLocalOverloadStateOptRef overload_state;
    Network::ListenerPtr listener =
        createListener(socket, callbacks, runtime_, listener_config, overload_state, *dispatcher_);
    Network::ListenerPtr listener2 =
        createListener(socket2, callbacks, runtime_, listener_config, overload_state, *dispatcher_);

    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
    tls_context.mutable_common_tls_context()
        ->mutable_tls_params()
        ->set_tls_minimum_protocol_version(tls_version);
    tls_context.mutable_common_tls_context()
        ->mutable_tls_params()
        ->set_tls_maximum_protocol_version(tls_version);

    auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
    Stats::TestUtil::TestStore client_stats_store;
    auto ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                              *client_stats_store.rootScope());
    Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
        socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
        ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

    Network::MockConnectionCallbacks client_connection_callbacks;
    client_connection->addConnectionCallbacks(client_connection_callbacks);
    client_connection->connect();

    SSL_SESSION* ssl_session = nullptr;
    Network::ConnectionPtr server_connection;
    Network::MockConnectionCallbacks server_connection_callbacks;
    EXPECT_CALL(callbacks, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& accepted_socket) -> void {
          Network::DownstreamTransportSocketFactory& tsf =
              accepted_socket->connectionInfoProvider().localAddress() ==
                      socket->connectionInfoProvider().localAddress()
                  ? *server_ssl_socket_factory
                  : *server2_ssl_socket_factory;
          server_connection = dispatcher_->createServerConnection(
              std::move(accepted_socket), tsf.createDownstreamTransportSocket(), stream_info_);
          server_connection->addConnectionCallbacks(server_connection_callbacks);
        });
    EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

    size_t connect_count = 0;
    auto close_from_server = [&]() {
      if (++connect_count == 2) {
        server_connection->close(Network::ConnectionCloseType::NoFlush);
      }
    };

    if (tls_version == TlsParameters::TLSv1_3) {
      // With TLS 1.3, the server sends session tickets after the handshake, and the client stores
      // them in its session cache. Close the connection from the server once both sides are
      // connected, so that the client reads the tickets before it sees the close.
      EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
          .WillOnce([&](Network::ConnectionEvent) -> void { close_from_server(); });
      EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
          .WillOnce([&](Network::ConnectionEvent) -> void { close_from_server(); });
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
          .WillOnce([&](Network::ConnectionEvent) -> void {
            ssl_session = ClientContextImplPeer::cachedSession(
                *ClientContextImplPeer::getClientContextImpl(*ssl_socket_factory),
                tls_context.sni());
            if (ssl_session != nullptr) {
              SSL_SESSION_up_ref(ssl_session);
              EXPECT_TRUE(SSL_SESSION_is_resumable(ssl_session));
            }
            dispatcher_->exit();
          });
    } else {
      EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
      EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
          .WillOnce([&](Network::ConnectionEvent) -> void {
            const SslHandshakerImpl* ssl_socket =
                dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
            ssl_session = SSL_get1_session(ssl_socket->ssl());
            EXPECT_TRUE(SSL_SESSION_is_resumable(ssl_session));
            server_connection->close(Network::ConnectionCloseType::NoFlush);
            client_connection->close(Network::ConnectionCloseType::NoFlush);
            dispatcher_->exit();
          });
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
    }

    dispatcher_->run(Event::Dispatcher::RunType::Block);
    ASSERT_NE(nullptr, ssl_session);

    EXPECT_EQ(1UL, server_stats_store.counter("ssl.handshake").value());
    EXPECT_EQ(1UL, server_stats_store.counter("ssl.no_certificate").value());

    client_connection = dispatcher_->createClientConnection(
        socket2->connectionInfoProvider().localAddress(),
        Network::Address::InstanceConstSharedPtr(),
        ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
    client_connection->addConnectionCallbacks(client_connection_callbacks);
    const SslHandshakerImpl* ssl_socket =
        dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
    SSL_set_session(ssl_socket->ssl(), ssl_session);
    SSL_SESSION_free(ssl_session);

    client_connection->connect();

    EXPECT_CALL(callbacks, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& accepted_socket) -> void {
          Network::DownstreamTransportSocketFactory& tsf =
              accepted_socket->connectionInfoProvider().localAddress() ==
                      socket->connectionInfoProvider().localAddress()
                  ? *server_ssl_socket_factory
                  : *server2_ssl_socket_factory;
          server_connection = dispatcher_->createServerConnection(
              std::move(accepted_socket), tsf.createDownstreamTransportSocket(), stream_info_);
          server_connection->addConnectionCallbacks(server_connection_callbacks);
        });
    EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));
    // The second server doesn't resume the session and requires a client certificate, which the
    // client doesn't have. With TLS 1.3, the client completes its handshake before the server
    // rejects the missing client certificate.
    if (tls_version == TlsParameters::TLSv1_3) {
      EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
    }
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose));
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });

    dispatcher_->run(Event::Dispatcher::RunType::Block);

    EXPECT_EQ(1UL, server_stats_store.counter("ssl.fail_verify_no_cert").value());
    // With TLS 1.3, closing the connected client calls SSL_shutdown(). OpenSSL fails that call
    // after the fatal alert, counting a second error.
    EXPECT_EQ(tls_version == TlsParameters::TLSv1_3 ? SSL_SELECT(1UL, 2UL) : 1UL,
              client_stats_store.counter("ssl.connection_error").value());
    EXPECT_EQ(0UL, server_stats_store.counter("ssl.session_reused").value());
    EXPECT_EQ(0UL, client_stats_store.counter("ssl.session_reused").value());
  }
}

// A certificate validator that doesn't support session resumption refuses a session that a
// context with the same session context id issued, while a validator that supports it resumes the
// session. The config of the timed test validator, which decides whether it supports resumption,
// isn't part of the session context id.
TEST_P(SslSocketTest, TicketSessionResumptionCertValidatorOptOut) {
  const auto server_ctx_yaml = [](absl::string_view validator_config) {
    return fmt::format(R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/ca_cert.pem"
      custom_validator_config:
        name: "envoy.tls.cert_validator.timed_cert_validator"
        typed_config:
          "@type": type.googleapis.com/test.common.config.DummyConfig
          a: "{}"
  session_ticket_keys:
    keys:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/ticket_key_a"
)EOF",
                       validator_config);
  };
  const std::string client_ctx_yaml = R"EOF(
    common_tls_context:
  )EOF";

  testTicketSessionResumption(server_ctx_yaml("first"), {}, server_ctx_yaml("second"), {},
                              client_ctx_yaml, /*expect_reuse=*/true, version_);
  testTicketSessionResumption(server_ctx_yaml("first"), {},
                              server_ctx_yaml(TimedCertValidatorFactory::NoSessionResumption), {},
                              client_ctx_yaml, /*expect_reuse=*/false, version_);
}

void SslSocketTest::testClientSessionResumption(const std::string& server_ctx_yaml,
                                                const std::string& client_ctx_yaml,
                                                bool expect_reuse,
                                                const Network::Address::IpVersion version) {
  InSequence s;

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);

  Stats::TestUtil::TestStore server_stats_store;
  Api::ApiPtr server_api = Api::createApiForTest(server_stats_store, time_system_);
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  ON_CALL(transport_socket_factory_context.server_context_, api())
      .WillByDefault(ReturnRef(*server_api));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_ctx_proto;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_ctx_proto);
  auto server_cfg = *ServerContextConfigImpl::create(server_ctx_proto,
                                                     transport_socket_factory_context, {}, false);
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version));
  NiceMock<Network::MockTcpListenerCallbacks> callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Api::ApiPtr api = Api::createApiForTest(server_stats_store, time_system_);
  Event::DispatcherPtr dispatcher(server_api->allocateDispatcher("test_thread"));
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      createListener(socket, callbacks, runtime_, listener_config, overload_state, *dispatcher);

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx_proto;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_ctx_proto);

  Stats::TestUtil::TestStore client_stats_store;
  Api::ApiPtr client_api = Api::createApiForTest(client_stats_store, time_system_);
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*client_api));

  auto client_cfg = *ClientContextConfigImpl::create(client_ctx_proto, client_factory_context);
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  size_t connect_count = 0;
  auto connect_second_time = [&connect_count, &server_connection]() {
    if (++connect_count == 2) {
      server_connection->close(Network::ConnectionCloseType::NoFlush);
    }
  };

  size_t close_count = 0;
  auto close_second_time = [&close_count, &dispatcher]() {
    if (++close_count == 2) {
      dispatcher->exit();
    }
  };

  // WillRepeatedly doesn't work with InSequence.
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    server_connection = dispatcher->createServerConnection(
        std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
        stream_info_);
    server_connection->addConnectionCallbacks(server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  // Both the client and the server default to a maximum version of TLS 1.3.
  const auto max_version = [](TlsParameters::TlsProtocol version) {
    return version == TlsParameters::TLS_AUTO ? TlsParameters::TLSv1_3 : version;
  };
  const bool expect_tls13 =
      max_version(
          client_ctx_proto.common_tls_context().tls_params().tls_maximum_protocol_version()) ==
          TlsParameters::TLSv1_3 &&
      max_version(
          server_ctx_proto.common_tls_context().tls_params().tls_maximum_protocol_version()) ==
          TlsParameters::TLSv1_3;

  // The order of "Connected" events depends on the version of the TLS protocol (1.3 or older).
  if (expect_tls13) {
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
  } else {
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
  }
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { close_second_time(); });
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { close_second_time(); });

  dispatcher->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(0UL, server_stats_store.counter("ssl.session_reused").value());
  EXPECT_EQ(0UL, client_stats_store.counter("ssl.session_reused").value());

  connect_count = 0;
  close_count = 0;

  client_connection = dispatcher->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  // WillRepeatedly doesn't work with InSequence.
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    server_connection = dispatcher->createServerConnection(
        std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
        stream_info_);
    server_connection->addConnectionCallbacks(server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  // The order of "Connected" events depends on the version of the TLS protocol (1.3 or older),
  // and whether or not the session was successfully resumed.
  if (expect_tls13 || expect_reuse) {
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
  } else {
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
  }
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { close_second_time(); });
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { close_second_time(); });

  dispatcher->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(expect_reuse ? 1UL : 0UL, server_stats_store.counter("ssl.session_reused").value());
  EXPECT_EQ(expect_reuse ? 1UL : 0UL, client_stats_store.counter("ssl.session_reused").value());
}

void SslSocketTest::testClientSessionResumptionSniSequence(
    const std::string& server_ctx_yaml, const std::string& client_ctx_yaml,
    const std::vector<uint64_t>& expected_reuse_counts, const Network::Address::IpVersion version) {
  ASSERT_EQ(3, expected_reuse_counts.size());

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);

  Stats::TestUtil::TestStore server_stats_store;
  Api::ApiPtr server_api = Api::createApiForTest(server_stats_store, time_system_);
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  ON_CALL(transport_socket_factory_context.server_context_, api())
      .WillByDefault(ReturnRef(*server_api));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_ctx_proto;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_ctx_proto);
  auto server_cfg = *ServerContextConfigImpl::create(server_ctx_proto,
                                                     transport_socket_factory_context, {}, false);
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version));
  NiceMock<Network::MockTcpListenerCallbacks> callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Event::DispatcherPtr dispatcher(server_api->allocateDispatcher("test_thread"));
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      createListener(socket, callbacks, runtime_, listener_config, overload_state, *dispatcher);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx_proto;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_ctx_proto);

  Stats::TestUtil::TestStore client_stats_store;
  Api::ApiPtr client_api = Api::createApiForTest(client_stats_store, time_system_);
  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*client_api));

  auto client_cfg = *ClientContextConfigImpl::create(client_ctx_proto, client_factory_context);
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());

  // Perform one real client/server TLS connection with the supplied SNI and
  // assert the cumulative session-reuse counters after both sides complete the
  // handshake.
  auto connect = [&](absl::string_view sni, uint64_t expected_reuse_count) {
    Network::ConnectionPtr server_connection;
    NiceMock<Network::MockConnectionCallbacks> server_connection_callbacks;
    NiceMock<Network::MockConnectionCallbacks> client_connection_callbacks;

    auto transport_socket_options =
        std::make_shared<Network::TransportSocketOptionsImpl>(std::string(sni));
    Network::ClientConnectionPtr client_connection = dispatcher->createClientConnection(
        socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
        client_ssl_socket_factory->createTransportSocket(transport_socket_options, nullptr),
        nullptr, nullptr);
    client_connection->addConnectionCallbacks(client_connection_callbacks);
    client_connection->connect();

    size_t connect_count = 0;
    auto connect_second_time = [&]() {
      if (++connect_count == 2) {
        EXPECT_EQ(expected_reuse_count, server_stats_store.counter("ssl.session_reused").value());
        EXPECT_EQ(expected_reuse_count, client_stats_store.counter("ssl.session_reused").value());
        // With TLS 1.3, the server sends session tickets after the handshake. Close the connection
        // from the server, so that the client reads the tickets before it sees the close.
        server_connection->close(Network::ConnectionCloseType::NoFlush);
      }
    };

    EXPECT_CALL(callbacks, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
          server_connection = dispatcher->createServerConnection(
              std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
              stream_info_);
          server_connection->addConnectionCallbacks(server_connection_callbacks);
        });
    EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

    EXPECT_CALL(server_connection_callbacks, onEvent(_)).Times(testing::AnyNumber());
    EXPECT_CALL(client_connection_callbacks, onEvent(_)).Times(testing::AnyNumber());
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connect_second_time(); });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher->exit(); });

    dispatcher->run(Event::Dispatcher::RunType::Block);
  };

  // Learn a session under SNI A, connect to SNI B, then return to SNI A. The
  // caller supplies cumulative reuse counts so the same real handshake scenario
  // can verify both the default SNI-scoped behavior and the runtime-guarded
  // rollback path.
  connect("a.example.com", expected_reuse_counts[0]);
  connect("b.example.com", expected_reuse_counts[1]);
  connect("a.example.com", expected_reuse_counts[2]);
}

void SslSocketTest::testClientSessionResumptionEndpointSequence(
    const std::string& server_a_ctx_yaml, const std::string& server_b_ctx_yaml,
    const std::string& client_ctx_yaml, bool expect_cross_endpoint_reuse,
    const Network::Address::IpVersion version) {
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);

  Stats::TestUtil::TestStore server_a_stats_store;
  Api::ApiPtr server_api = Api::createApiForTest(server_a_stats_store, time_system_);
  NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  ON_CALL(transport_socket_factory_context.server_context_, api())
      .WillByDefault(ReturnRef(*server_api));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_a_ctx_proto;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_a_ctx_yaml), server_a_ctx_proto);
  auto server_a_cfg = *ServerContextConfigImpl::create(server_a_ctx_proto,
                                                       transport_socket_factory_context, {}, false);
  auto server_a_ssl_socket_factory = *ServerSslSocketFactory::create(
      std::move(server_a_cfg), manager, *server_a_stats_store.rootScope());

  Stats::TestUtil::TestStore server_b_stats_store;
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_b_ctx_proto;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_b_ctx_yaml), server_b_ctx_proto);
  auto server_b_cfg = *ServerContextConfigImpl::create(server_b_ctx_proto,
                                                       transport_socket_factory_context, {}, false);
  auto server_b_ssl_socket_factory = *ServerSslSocketFactory::create(
      std::move(server_b_cfg), manager, *server_b_stats_store.rootScope());

  auto socket_a = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version));
  auto socket_b = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version));
  NiceMock<Network::MockTcpListenerCallbacks> callbacks_a;
  NiceMock<Network::MockTcpListenerCallbacks> callbacks_b;
  NiceMock<Network::MockListenerConfig> listener_config;
  Event::DispatcherPtr dispatcher(server_api->allocateDispatcher("test_thread"));
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener_a =
      createListener(socket_a, callbacks_a, runtime_, listener_config, overload_state, *dispatcher);
  Network::ListenerPtr listener_b =
      createListener(socket_b, callbacks_b, runtime_, listener_config, overload_state, *dispatcher);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_ctx_proto;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_ctx_proto);

  Stats::TestUtil::TestStore client_stats_store;
  Api::ApiPtr client_api = Api::createApiForTest(client_stats_store, time_system_);
  NiceMock<Server::Configuration::MockTransportSocketFactoryContext> client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*client_api));

  auto client_cfg = *ClientContextConfigImpl::create(client_ctx_proto, client_factory_context);
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());

  auto connect = [&](Network::Test::TcpListenSocketImmediateListen& socket,
                     Network::MockTcpListenerCallbacks& callbacks,
                     ServerSslSocketFactory& server_ssl_socket_factory,
                     Stats::TestUtil::TestStore& server_stats_store,
                     uint64_t expected_server_reuse_count, uint64_t expected_client_reuse_count) {
    auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
    host->address_ = socket.connectionInfoProvider().localAddress();
    ON_CALL(*host, address()).WillByDefault(Return(host->address_));

    Network::ConnectionPtr server_connection;
    NiceMock<Network::MockConnectionCallbacks> server_connection_callbacks;
    NiceMock<Network::MockConnectionCallbacks> client_connection_callbacks;

    Network::ClientConnectionPtr client_connection = dispatcher->createClientConnection(
        host->address(), Network::Address::InstanceConstSharedPtr(),
        client_ssl_socket_factory->createTransportSocket(nullptr, host), nullptr, nullptr);
    client_connection->addConnectionCallbacks(client_connection_callbacks);
    client_connection->connect();

    size_t connect_count = 0;
    auto connection_complete = [&]() {
      if (++connect_count == 2) {
        EXPECT_EQ(expected_server_reuse_count,
                  server_stats_store.counter("ssl.session_reused").value());
        EXPECT_EQ(expected_client_reuse_count,
                  client_stats_store.counter("ssl.session_reused").value());
        // With TLS 1.3, the server sends session tickets after the handshake. Close the connection
        // from the server, so that the client reads the tickets before it sees the close.
        server_connection->close(Network::ConnectionCloseType::NoFlush);
      }
    };

    EXPECT_CALL(callbacks, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
          server_connection = dispatcher->createServerConnection(
              std::move(socket), server_ssl_socket_factory.createDownstreamTransportSocket(),
              stream_info_);
          server_connection->addConnectionCallbacks(server_connection_callbacks);
        });
    EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

    EXPECT_CALL(server_connection_callbacks, onEvent(_)).Times(testing::AnyNumber());
    EXPECT_CALL(client_connection_callbacks, onEvent(_)).Times(testing::AnyNumber());
    EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connection_complete(); });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { connection_complete(); });
    EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher->exit(); });

    dispatcher->run(Event::Dispatcher::RunType::Block);
  };

  const uint64_t cross_endpoint_reuse_count = expect_cross_endpoint_reuse ? 1 : 0;
  connect(*socket_a, callbacks_a, *server_a_ssl_socket_factory, server_a_stats_store, 0, 0);
  connect(*socket_b, callbacks_b, *server_b_ssl_socket_factory, server_b_stats_store,
          cross_endpoint_reuse_count, cross_endpoint_reuse_count);
  connect(*socket_a, callbacks_a, *server_a_ssl_socket_factory, server_a_stats_store, 1,
          cross_endpoint_reuse_count + 1);
  connect(*socket_b, callbacks_b, *server_b_ssl_socket_factory, server_b_stats_store,
          cross_endpoint_reuse_count + 1, cross_endpoint_reuse_count + 2);
}

TEST_P(SslSocketTest, ClientSessionCacheDoesNotCrossSni) {
  ClientSessionCacheTestContext context(R"EOF(
common_tls_context:
max_session_keys: 2
)EOF");

  auto sni_a_options = std::make_shared<Network::TransportSocketOptionsImpl>("a.example.com");
  auto sni_b_options = std::make_shared<Network::TransportSocketOptionsImpl>("b.example.com");

  auto ssl_a_or_error = context.clientContext().newSsl(sni_a_options, nullptr);
  ASSERT_TRUE(ssl_a_or_error.ok()) << ssl_a_or_error.status();
  auto ssl_a = std::move(ssl_a_or_error.value());
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_a.get(),
                                                 ClientContextImplPeer::newSession(ssl_a.get())));

  auto ssl_b_or_error = context.clientContext().newSsl(sni_b_options, nullptr);
  ASSERT_TRUE(ssl_b_or_error.ok()) << ssl_b_or_error.status();
  auto ssl_b = std::move(ssl_b_or_error.value());
  EXPECT_EQ(nullptr,
            ClientContextImplPeer::cachedSession(context.clientContext(), "b.example.com"));

  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_b.get(),
                                                 ClientContextImplPeer::newSession(ssl_b.get())));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedSni(context.clientContext(), "a.example.com"));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedSni(context.clientContext(), "b.example.com"));
  EXPECT_NE(ClientContextImplPeer::cachedSession(context.clientContext(), "a.example.com"),
            ClientContextImplPeer::cachedSession(context.clientContext(), "b.example.com"));
}

TEST_P(SslSocketTest, ClientSessionCacheUsesContextWideCacheWhenSniScopeDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.scope_upstream_tls_session_cache_by_sni", "false"}});

  ClientSessionCacheTestContext context(R"EOF(
common_tls_context:
max_session_keys: 2
)EOF");

  auto sni_a_options = std::make_shared<Network::TransportSocketOptionsImpl>("a.example.com");
  auto sni_b_options = std::make_shared<Network::TransportSocketOptionsImpl>("b.example.com");

  auto ssl_a_or_error = context.clientContext().newSsl(sni_a_options, nullptr);
  ASSERT_TRUE(ssl_a_or_error.ok()) << ssl_a_or_error.status();
  auto ssl_a = std::move(ssl_a_or_error.value());
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_a.get(),
                                                 ClientContextImplPeer::newSession(ssl_a.get())));

  SSL_SESSION* cached_session =
      ClientContextImplPeer::cachedContextSession(context.clientContext());
  ASSERT_NE(nullptr, cached_session);
  EXPECT_EQ(1, ClientContextImplPeer::cachedContextSessionCount(context.clientContext()));
  EXPECT_TRUE(ClientContextImplPeer::cachedSniNames(context.clientContext()).empty());
}

TEST_P(SslSocketTest, ClientSessionCacheKeepsConfiguredSessionCount) {
  ClientSessionCacheTestContext context(R"EOF(
common_tls_context:
max_session_keys: 2
)EOF");

  const auto options =
      std::make_shared<Network::TransportSocketOptionsImpl>("sessions.example.com");
  auto ssl_or_error = context.clientContext().newSsl(options, nullptr);
  ASSERT_TRUE(ssl_or_error.ok()) << ssl_or_error.status();
  auto ssl = std::move(ssl_or_error.value());
  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(1,
              ClientContextImplPeer::newSessionKey(context.clientContext(), ssl.get(),
                                                   ClientContextImplPeer::newSession(ssl.get())));
  }

  EXPECT_EQ(2, ClientContextImplPeer::cachedSessionCount(context.clientContext(),
                                                         "sessions.example.com"));
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(context.clientContext()));
}

TEST_P(SslSocketTest, ClientSessionCacheCachesSessionWithoutSni) {
  ClientSessionCacheTestContext context(R"EOF(
common_tls_context:
max_session_keys: 1
)EOF");

  auto ssl_or_error = context.clientContext().newSsl(nullptr, nullptr);
  ASSERT_TRUE(ssl_or_error.ok()) << ssl_or_error.status();
  auto ssl = std::move(ssl_or_error.value());
  ASSERT_EQ(1, ClientContextImplPeer::newSessionKey(context.clientContext(), ssl.get(),
                                                    ClientContextImplPeer::newSession(ssl.get())));

  SSL_SESSION* cached_session = ClientContextImplPeer::cachedSession(context.clientContext(), "");
  ASSERT_NE(nullptr, cached_session);
  EXPECT_TRUE(ClientContextImplPeer::hasCachedSni(context.clientContext(), ""));
  EXPECT_EQ(1, ClientContextImplPeer::cachedSniSessionCount(context.clientContext()));
}

TEST_P(SslSocketTest, ClientSessionCacheUsesEffectiveSniPrecedence) {
  ClientSessionCacheTestContext context(R"EOF(
sni: static.example.com
auto_host_sni: true
common_tls_context:
max_session_keys: 3
)EOF");

  auto ssl_static_or_error = context.clientContext().newSsl(nullptr, nullptr);
  ASSERT_TRUE(ssl_static_or_error.ok()) << ssl_static_or_error.status();
  auto ssl_static = std::move(ssl_static_or_error.value());
  ASSERT_EQ(
      1, ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_static.get(),
                                              ClientContextImplPeer::newSession(ssl_static.get())));

  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  host->hostname_ = "host.example.com";
  auto ssl_host_or_error = context.clientContext().newSsl(nullptr, host);
  ASSERT_TRUE(ssl_host_or_error.ok()) << ssl_host_or_error.status();
  auto ssl_host = std::move(ssl_host_or_error.value());
  ASSERT_EQ(
      1, ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_host.get(),
                                              ClientContextImplPeer::newSession(ssl_host.get())));

  auto override_options =
      std::make_shared<Network::TransportSocketOptionsImpl>("override.example.com");
  auto ssl_override_or_error = context.clientContext().newSsl(override_options, host);
  ASSERT_TRUE(ssl_override_or_error.ok()) << ssl_override_or_error.status();
  auto ssl_override = std::move(ssl_override_or_error.value());
  ASSERT_EQ(1, ClientContextImplPeer::newSessionKey(
                   context.clientContext(), ssl_override.get(),
                   ClientContextImplPeer::newSession(ssl_override.get())));

  EXPECT_TRUE(ClientContextImplPeer::hasCachedSni(context.clientContext(), "static.example.com"));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedSni(context.clientContext(), "host.example.com"));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedSni(context.clientContext(), "override.example.com"));
}

TEST_P(SslSocketTest, ClientSessionCachePrefersExactEndpoint) {
  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 2
)EOF");

  const auto host_a = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 1));
  const auto host_b = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 2));

  auto ssl_a_or_error = context.clientContext().newSsl(nullptr, host_a);
  ASSERT_TRUE(ssl_a_or_error.ok()) << ssl_a_or_error.status();
  auto ssl_a = std::move(ssl_a_or_error.value());
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_a.get(),
                                                 ClientContextImplPeer::newSession(ssl_a.get())));
  SSL_SESSION* session_a = ClientContextImplPeer::cachedEndpointSession(
      context.clientContext(), "service.example.com", sessionCacheEndpoint(version_, 1));
  ASSERT_NE(nullptr, session_a);

  auto ssl_b_or_error = context.clientContext().newSsl(nullptr, host_b);
  ASSERT_TRUE(ssl_b_or_error.ok()) << ssl_b_or_error.status();
  auto ssl_b = std::move(ssl_b_or_error.value());
  EXPECT_EQ(session_a, SSL_get_session(ssl_b.get()));
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_b.get(),
                                                 ClientContextImplPeer::newSession(ssl_b.get())));
  SSL_SESSION* session_b = ClientContextImplPeer::cachedEndpointSession(
      context.clientContext(), "service.example.com", sessionCacheEndpoint(version_, 2));
  ASSERT_NE(nullptr, session_b);
  EXPECT_NE(session_a, session_b);

  auto ssl_a_again_or_error = context.clientContext().newSsl(nullptr, host_a);
  ASSERT_TRUE(ssl_a_again_or_error.ok()) << ssl_a_again_or_error.status();
  EXPECT_EQ(session_a, SSL_get_session(ssl_a_again_or_error.value().get()));

  auto ssl_b_again_or_error = context.clientContext().newSsl(nullptr, host_b);
  ASSERT_TRUE(ssl_b_again_or_error.ok()) << ssl_b_again_or_error.status();
  EXPECT_EQ(session_b, SSL_get_session(ssl_b_again_or_error.value().get()));
}

// TLS 1.2 and TLS 1.3 resume differently: TLS 1.3 tickets arrive after the handshake and are
// single-use, so endpoint-scoped selection is checked with both.
constexpr std::array<absl::string_view, 2> kEndpointResumptionTlsVersions = {"TLSv1_2", "TLSv1_3"};

std::string endpointResumptionServerYaml(absl::string_view tls_version,
                                         absl::string_view ticket_key_file) {
  return fmt::format(R"EOF(
common_tls_context:
  tls_params:
    tls_minimum_protocol_version: {0}
    tls_maximum_protocol_version: {0}
  tls_certificates:
    certificate_chain:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_cert.pem"
    private_key:
      filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/unittest_key.pem"
session_ticket_keys:
  keys:
    filename: "{{{{ test_rundir }}}}/test/common/tls/test_data/{1}"
)EOF",
                     tls_version, ticket_key_file);
}

std::string endpointResumptionClientYaml(absl::string_view tls_version, uint32_t max_session_keys) {
  return fmt::format(R"EOF(
sni: service.example.com
common_tls_context:
  tls_params:
    tls_minimum_protocol_version: {0}
    tls_maximum_protocol_version: {0}
max_session_keys: {1}
)EOF",
                     tls_version, max_session_keys);
}

TEST_P(SslSocketTest, ClientSessionCacheResumesAcrossIndependentEndpoints) {
  // A TLS 1.3 server sends two tickets per connection, and an offered ticket leaves the cache even
  // when the server rejects it. Four keys keep both endpoints' tickets for the whole sequence.
  constexpr uint32_t kMaxSessionKeys = 4;
  for (const absl::string_view tls_version : kEndpointResumptionTlsVersions) {
    SCOPED_TRACE(tls_version);
    testClientSessionResumptionEndpointSequence(
        endpointResumptionServerYaml(tls_version, "ticket_key_a"),
        endpointResumptionServerYaml(tls_version, "ticket_key_b"),
        endpointResumptionClientYaml(tls_version, kMaxSessionKeys), false, version_);
  }
}

TEST_P(SslSocketTest, ClientSessionCacheFallsBackAcrossEndpointsWithSharedTicketKeys) {
  // Every connection after the first one resumes, so later connections need the tickets that a
  // server sends on a resumed handshake. An OpenSSL server sends a TLS 1.3 ticket there only when
  // the ticket key callback asks for renewal, and Envoy asks only when an older key decrypted it.
#ifdef ENVOY_SSL_OPENSSL
  constexpr std::array<absl::string_view, 1> kTlsVersions = {"TLSv1_2"};
#else
  constexpr std::array<absl::string_view, 2> kTlsVersions = kEndpointResumptionTlsVersions;
#endif
  // With the default single key, every cached TLS 1.3 ticket is its owner's last one, so
  // cross-endpoint reuse depends on an endpoint miss taking another endpoint's last ticket.
  constexpr std::array<uint32_t, 2> kMaxSessionKeys = {1, 4};
  for (const absl::string_view tls_version : kTlsVersions) {
    for (const uint32_t max_session_keys : kMaxSessionKeys) {
      SCOPED_TRACE(absl::StrCat(tls_version, " max_session_keys=", max_session_keys));
      const std::string server_ctx_yaml = endpointResumptionServerYaml(tls_version, "ticket_key_a");
      testClientSessionResumptionEndpointSequence(
          server_ctx_yaml, server_ctx_yaml,
          endpointResumptionClientYaml(tls_version, max_session_keys), true, version_);
    }
  }
}

TEST_P(SslSocketTest, ClientSessionCacheEndpointIdentityIncludesAddressAndPort) {
  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 3
)EOF");

  auto add_session = [&](Network::Address::InstanceConstSharedPtr address) {
    auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
    host->address_ = std::move(address);
    ON_CALL(*host, address()).WillByDefault(Return(host->address_));
    auto ssl_or_error = context.clientContext().newSsl(nullptr, host);
    ASSERT_TRUE(ssl_or_error.ok()) << ssl_or_error.status();
    auto ssl = std::move(ssl_or_error.value());
    EXPECT_EQ(1,
              ClientContextImplPeer::newSessionKey(context.clientContext(), ssl.get(),
                                                   ClientContextImplPeer::newSession(ssl.get())));
  };

  // The same address with another port, and another address with the same port, are distinct
  // endpoints. IPv6 endpoints are bracketed so the port cannot be read as part of the address.
  const std::vector<std::string> endpoints =
      version_ == Network::Address::IpVersion::v4
          ? std::vector<std::string>{"10.0.0.1:9000", "10.0.0.1:9001", "10.0.0.2:9000"}
          : std::vector<std::string>{"[2001:db8::1]:9000", "[2001:db8::1]:9001",
                                     "[2001:db8::2]:9000"};
  for (const std::string& endpoint : endpoints) {
    add_session(*Network::Utility::resolveUrl(absl::StrCat("tcp://", endpoint)));
  }

  for (const std::string& endpoint : endpoints) {
    EXPECT_TRUE(ClientContextImplPeer::hasCachedEndpoint(context.clientContext(),
                                                         "service.example.com", endpoint))
        << endpoint;
  }
  EXPECT_EQ(3, ClientContextImplPeer::cachedSniSessionCount(context.clientContext()));
}

TEST_P(SslSocketTest, ClientSessionCacheEndpointScopeHandlesEmptySni) {
  ClientSessionCacheTestContext context(R"EOF(
common_tls_context:
max_session_keys: 2
)EOF");

  const auto host_a = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 1));
  const auto host_b = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 2));

  auto ssl_a_or_error = context.clientContext().newSsl(nullptr, host_a);
  ASSERT_TRUE(ssl_a_or_error.ok()) << ssl_a_or_error.status();
  auto ssl_a = std::move(ssl_a_or_error.value());
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_a.get(),
                                                 ClientContextImplPeer::newSession(ssl_a.get())));

  auto ssl_b_or_error = context.clientContext().newSsl(nullptr, host_b);
  ASSERT_TRUE(ssl_b_or_error.ok()) << ssl_b_or_error.status();
  auto ssl_b = std::move(ssl_b_or_error.value());
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_b.get(),
                                                 ClientContextImplPeer::newSession(ssl_b.get())));

  EXPECT_EQ(1, ClientContextImplPeer::cachedEndpointSessionCount(
                   context.clientContext(), "", sessionCacheEndpoint(version_, 1)));
  EXPECT_EQ(1, ClientContextImplPeer::cachedEndpointSessionCount(
                   context.clientContext(), "", sessionCacheEndpoint(version_, 2)));
}

TEST_P(SslSocketTest, ClientSessionCacheWithoutHostUsesSniFallback) {
  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 1
)EOF");

  const auto host = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 1));
  auto ssl_with_host_or_error = context.clientContext().newSsl(nullptr, host);
  ASSERT_TRUE(ssl_with_host_or_error.ok()) << ssl_with_host_or_error.status();
  auto ssl_with_host = std::move(ssl_with_host_or_error.value());
  ASSERT_EQ(1, ClientContextImplPeer::newSessionKey(
                   context.clientContext(), ssl_with_host.get(),
                   ClientContextImplPeer::newSession(ssl_with_host.get())));
  SSL_SESSION* cached_session =
      ClientContextImplPeer::cachedSession(context.clientContext(), "service.example.com");

  auto ssl_without_host_or_error = context.clientContext().newSsl(nullptr, nullptr);
  ASSERT_TRUE(ssl_without_host_or_error.ok()) << ssl_without_host_or_error.status();
  EXPECT_EQ(cached_session, SSL_get_session(ssl_without_host_or_error.value().get()));
}

TEST_P(SslSocketTest, ClientSessionCacheRemovesEmptyEndpointBucketAfterGlobalEviction) {
  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 2
)EOF");

  auto add_session = [&](absl::string_view address) -> Upstream::HostDescriptionConstSharedPtr {
    auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
    host->address_ = *Network::Utility::resolveUrl(absl::StrCat("tcp://", address));
    ON_CALL(*host, address()).WillByDefault(Return(host->address_));
    auto ssl_or_error = context.clientContext().newSsl(nullptr, host);
    EXPECT_TRUE(ssl_or_error.ok()) << ssl_or_error.status();
    if (!ssl_or_error.ok()) {
      return nullptr;
    }
    auto ssl = std::move(ssl_or_error.value());
    EXPECT_EQ(1,
              ClientContextImplPeer::newSessionKey(context.clientContext(), ssl.get(),
                                                   ClientContextImplPeer::newSession(ssl.get())));
    return host;
  };

  auto host_a = add_session(sessionCacheEndpoint(version_, 1));
  ASSERT_NE(nullptr, host_a);
  ASSERT_NE(nullptr, add_session(sessionCacheEndpoint(version_, 2)));

  auto use_a_or_error = context.clientContext().newSsl(nullptr, host_a);
  ASSERT_TRUE(use_a_or_error.ok()) << use_a_or_error.status();

  add_session(sessionCacheEndpoint(version_, 3));

  EXPECT_TRUE(ClientContextImplPeer::hasCachedEndpoint(
      context.clientContext(), "service.example.com", sessionCacheEndpoint(version_, 1)));
  EXPECT_FALSE(ClientContextImplPeer::hasCachedEndpoint(
      context.clientContext(), "service.example.com", sessionCacheEndpoint(version_, 2)));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedEndpoint(
      context.clientContext(), "service.example.com", sessionCacheEndpoint(version_, 3)));
  EXPECT_EQ(2, ClientContextImplPeer::cachedSniSessionCount(context.clientContext()));
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(context.clientContext()));
}

TEST_P(SslSocketTest, ClientSessionCacheRemovesSingleUseSessionFromEveryIndex) {
  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 4
)EOF");
  ClientContextImpl& cache = context.clientContext();
  const auto host_a = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 1));
  const auto host_b = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 2));
  const auto host_c = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 3));

  // Open both connections before any ticket arrives, so neither takes a ticket from the cache.
  const auto ssl_a = context.newSsl(host_a);
  const auto ssl_b = context.newSsl(host_b);
  const auto session_a1 = context.deliverSession(ssl_a.get(), TLS1_3_VERSION);
  const auto session_a2 = context.deliverSession(ssl_a.get(), TLS1_3_VERSION);
  const auto session_b = context.deliverSession(ssl_b.get(), TLS1_3_VERSION);

  // An endpoint hit takes the endpoint's newest ticket, even though B's ticket is newer for the
  // SNI as a whole, and removes only that ticket.
  EXPECT_EQ(session_a2.get(), context.sessionOffered(host_a).get());
  EXPECT_EQ(1, ClientContextImplPeer::cachedEndpointSessionCount(
                   cache, "service.example.com", sessionCacheEndpoint(version_, 1)));
  EXPECT_EQ(2, ClientContextImplPeer::cachedSessionCount(cache, "service.example.com"));
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(cache));

  // An endpoint miss falls back to the SNI's newest ticket and removes it from the endpoint that
  // learned it.
  EXPECT_EQ(session_b.get(), context.sessionOffered(host_c).get());
  EXPECT_FALSE(ClientContextImplPeer::hasCachedEndpoint(cache, "service.example.com",
                                                        sessionCacheEndpoint(version_, 2)));
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(cache));

  EXPECT_EQ(session_a1.get(), context.sessionOffered(host_a).get());
  EXPECT_FALSE(ClientContextImplPeer::hasCachedSni(cache, "service.example.com"));
  EXPECT_EQ(0, ClientContextImplPeer::cachedSniSessionCount(cache));
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(cache));

  EXPECT_EQ(nullptr, context.sessionOffered(host_a).get());
}

TEST_P(SslSocketTest, ClientSessionCacheRetainsReusableSessionAsMostRecentlyUsed) {
  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 3
)EOF");
  ClientContextImpl& cache = context.clientContext();
  const auto host_a = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 1));
  const auto host_b = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 2));
  const auto host_c = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 3));
  const auto host_d = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 4));
  const auto unseen_host = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 5));

  const auto session_a = context.learnSession(host_a);
  context.learnSession(host_b);
  const auto session_c = context.learnSession(host_c);
  EXPECT_EQ(session_c.get(), context.sessionOffered(unseen_host).get());

  // Reusing A keeps it cached and makes it the newest session for the SNI.
  EXPECT_EQ(session_a.get(), context.sessionOffered(host_a).get());
  EXPECT_EQ(session_a.get(), context.sessionOffered(host_a).get());
  EXPECT_EQ(3, ClientContextImplPeer::cachedSniSessionCount(cache));
  EXPECT_EQ(session_a.get(), context.sessionOffered(unseen_host).get());
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(cache));

  // B is now the least recently used session globally, so D's session evicts it rather than A's.
  context.learnSession(host_d);
  EXPECT_TRUE(ClientContextImplPeer::hasCachedEndpoint(cache, "service.example.com",
                                                       sessionCacheEndpoint(version_, 1)));
  EXPECT_FALSE(ClientContextImplPeer::hasCachedEndpoint(cache, "service.example.com",
                                                        sessionCacheEndpoint(version_, 2)));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedEndpoint(cache, "service.example.com",
                                                       sessionCacheEndpoint(version_, 3)));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedEndpoint(cache, "service.example.com",
                                                       sessionCacheEndpoint(version_, 4)));
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(cache));
}

TEST_P(SslSocketTest, ClientSessionCacheKeepsIndexesConsistentWithManySessionsForOneSni) {
  constexpr size_t kEndpoints = 64;
  constexpr size_t kSessionsPerEndpoint = 8;
  constexpr size_t kMaxSessionKeys = kEndpoints * kSessionsPerEndpoint;
  ClientSessionCacheTestContext context(fmt::format(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: {}
)EOF",
                                                    kMaxSessionKeys));
  ClientContextImpl& cache = context.clientContext();

  auto endpoint = [this](size_t index) { return sessionCacheEndpoint(version_, index + 1); };
  std::vector<Upstream::HostDescriptionConstSharedPtr> hosts;
  for (size_t i = 0; i < kEndpoints; ++i) {
    hosts.push_back(ClientSessionCacheTestContext::hostAt(endpoint(i)));
  }

  // Interleave endpoints so each endpoint's sessions are spread across the whole SNI list.
  std::vector<bssl::UniquePtr<SSL_SESSION>> newest_by_endpoint(kEndpoints);
  for (size_t round = 0; round < kSessionsPerEndpoint; ++round) {
    for (size_t i = 0; i < kEndpoints; ++i) {
      newest_by_endpoint[i] = context.learnSession(hosts[i]);
    }
  }
  ASSERT_EQ(kMaxSessionKeys, ClientContextImplPeer::cachedSniSessionCount(cache));
  ASSERT_TRUE(ClientContextImplPeer::indexesConsistent(cache));

  for (size_t i = 0; i < kEndpoints; ++i) {
    EXPECT_EQ(newest_by_endpoint[i].get(), context.sessionOffered(hosts[i]).get())
        << "endpoint " << endpoint(i);
  }
  ASSERT_TRUE(ClientContextImplPeer::indexesConsistent(cache));

  // The reused sessions are now the most recent, so a new endpoint's sessions evict the oldest
  // untouched session of every existing endpoint.
  const auto new_host =
      ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, kEndpoints + 1));
  for (size_t i = 0; i < kEndpoints; ++i) {
    context.learnSession(new_host);
  }
  EXPECT_EQ(kMaxSessionKeys, ClientContextImplPeer::cachedSniSessionCount(cache));
  EXPECT_EQ(kEndpoints,
            ClientContextImplPeer::cachedEndpointSessionCount(
                cache, "service.example.com", sessionCacheEndpoint(version_, kEndpoints + 1)));
  for (size_t i = 0; i < kEndpoints; ++i) {
    EXPECT_EQ(kSessionsPerEndpoint - 1, ClientContextImplPeer::cachedEndpointSessionCount(
                                            cache, "service.example.com", endpoint(i)))
        << "endpoint " << endpoint(i);
    EXPECT_EQ(newest_by_endpoint[i].get(), context.sessionOffered(hosts[i]).get())
        << "endpoint " << endpoint(i);
  }
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(cache));
}

TEST_P(SslSocketTest, ClientSessionCacheKeysByThePeerAddressOverride) {
  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 4
)EOF");
  ClientContextImpl& cache = context.clientContext();
  const auto host = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 1));
  auto peer_options = [&](const std::string& endpoint) {
    return std::make_shared<Network::PeerAddressDecoratingTransportSocketOptions>(
        *Network::Utility::resolveUrl(absl::StrCat("tcp://", endpoint)), nullptr);
  };
  // A health check to another port of the host, and a Happy Eyeballs attempt to another address
  // of the host, reach peers that can have their own ticket keys.
  const std::string health_check_endpoint = sessionCacheEndpoint(version_, 1, 9001);
  const std::string alternate_endpoint = sessionCacheEndpoint(version_, 2);

  const auto data_session = context.learnSession(host);
  const auto health_check_session = context.learnSession(host, peer_options(health_check_endpoint));
  const auto alternate_session = context.learnSession(host, peer_options(alternate_endpoint));

  for (const std::string& endpoint :
       {sessionCacheEndpoint(version_, 1), health_check_endpoint, alternate_endpoint}) {
    EXPECT_EQ(1, ClientContextImplPeer::cachedEndpointSessionCount(cache, "service.example.com",
                                                                   endpoint))
        << endpoint;
  }
  EXPECT_EQ(data_session.get(), context.sessionOffered(host).get());
  EXPECT_EQ(health_check_session.get(),
            context.sessionOffered(host, peer_options(health_check_endpoint)).get());
  EXPECT_EQ(alternate_session.get(),
            context.sessionOffered(host, peer_options(alternate_endpoint)).get());
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(cache));
}

TEST_P(SslSocketTest, ClientSessionCacheKeysProxiedConnectionsByTheHostAddress) {
  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 2
)EOF");
  ClientContextImpl& cache = context.clientContext();
  const auto host = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 1));
  const std::string proxy_endpoint = sessionCacheEndpoint(version_, 9, 3128);
  // Upstream connection code reports no peer address override for proxied connections, because
  // the proxy tunnels to the host.
  auto proxied_options = std::make_shared<Network::TransportSocketOptionsImpl>(
      "", std::vector<std::string>(), std::vector<std::string>(), std::vector<std::string>(),
      std::nullopt, std::make_unique<StreamInfo::FilterState::Objects>(),
      std::make_unique<Network::TransportSocketOptions::Http11ProxyInfo>(
          "service.example.com:443",
          *Network::Utility::resolveUrl(absl::StrCat("tcp://", proxy_endpoint))));

  const auto proxied_session = context.learnSession(host, proxied_options);
  EXPECT_EQ(1, ClientContextImplPeer::cachedEndpointSessionCount(
                   cache, "service.example.com", sessionCacheEndpoint(version_, 1)));
  EXPECT_FALSE(
      ClientContextImplPeer::hasCachedEndpoint(cache, "service.example.com", proxy_endpoint));
  EXPECT_EQ(proxied_session.get(), context.sessionOffered(host).get());
}

TEST_P(SslSocketTest, ClientSessionCacheUsesSniScopeWhenEndpointScopeDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.scope_upstream_tls_session_cache_by_endpoint", "false"}});

  ClientSessionCacheTestContext context(R"EOF(
sni: service.example.com
common_tls_context:
max_session_keys: 2
)EOF");

  const auto host_a = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 1));
  const auto host_b = ClientSessionCacheTestContext::hostAt(sessionCacheEndpoint(version_, 2));

  auto ssl_a_or_error = context.clientContext().newSsl(nullptr, host_a);
  ASSERT_TRUE(ssl_a_or_error.ok()) << ssl_a_or_error.status();
  auto ssl_a = std::move(ssl_a_or_error.value());
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_a.get(),
                                                 ClientContextImplPeer::newSession(ssl_a.get())));
  SSL_SESSION* session_a = ClientContextImplPeer::cachedEndpointSession(
      context.clientContext(), "service.example.com", sessionCacheEndpoint(version_, 1));

  auto ssl_b_or_error = context.clientContext().newSsl(nullptr, host_b);
  ASSERT_TRUE(ssl_b_or_error.ok()) << ssl_b_or_error.status();
  auto ssl_b = std::move(ssl_b_or_error.value());
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_b.get(),
                                                 ClientContextImplPeer::newSession(ssl_b.get())));
  SSL_SESSION* session_b = ClientContextImplPeer::cachedEndpointSession(
      context.clientContext(), "service.example.com", sessionCacheEndpoint(version_, 2));
  ASSERT_NE(session_a, session_b);

  auto ssl_a_again_or_error = context.clientContext().newSsl(nullptr, host_a);
  ASSERT_TRUE(ssl_a_again_or_error.ok()) << ssl_a_again_or_error.status();
  EXPECT_EQ(session_b, SSL_get_session(ssl_a_again_or_error.value().get()));
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(context.clientContext()));
}

TEST_P(SslSocketTest, ClientSessionCacheEvictsGloballyLeastRecentlyUsedSession) {
  ClientSessionCacheTestContext context(R"EOF(
common_tls_context:
max_session_keys: 2
)EOF");

  auto add_session = [&](absl::string_view sni) -> bssl::UniquePtr<SSL> {
    auto options = std::make_shared<Network::TransportSocketOptionsImpl>(std::string(sni));
    auto ssl_or_error = context.clientContext().newSsl(options, nullptr);
    if (!ssl_or_error.ok()) {
      ADD_FAILURE() << ssl_or_error.status();
      return nullptr;
    }
    auto ssl = std::move(ssl_or_error.value());
    EXPECT_EQ(1,
              ClientContextImplPeer::newSessionKey(context.clientContext(), ssl.get(),
                                                   ClientContextImplPeer::newSession(ssl.get())));
    return ssl;
  };

  auto ssl_a = add_session("a.example.com");
  ASSERT_NE(nullptr, ssl_a);
  add_session("b.example.com");
  ASSERT_EQ(2, ClientContextImplPeer::cachedSniSessionCount(context.clientContext()));

  // Learning a newer session for A makes A most recently used and evicts A's
  // older session, making B the next global eviction candidate.
  ASSERT_EQ(1,
            ClientContextImplPeer::newSessionKey(context.clientContext(), ssl_a.get(),
                                                 ClientContextImplPeer::newSession(ssl_a.get())));
  add_session("c.example.com");

  EXPECT_EQ(2, ClientContextImplPeer::cachedSniSessionCount(context.clientContext()));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedSni(context.clientContext(), "a.example.com"));
  EXPECT_FALSE(ClientContextImplPeer::hasCachedSni(context.clientContext(), "b.example.com"));
  EXPECT_TRUE(ClientContextImplPeer::hasCachedSni(context.clientContext(), "c.example.com"));
  EXPECT_TRUE(ClientContextImplPeer::indexesConsistent(context.clientContext()));
}

TEST_P(SslSocketTest, ClientSessionCacheDoesNotReuseAcrossSniHandshake) {
  // Regression scenario: one upstream client TLS context connects to multiple
  // logical hosts distinguished by SNI. A session learned for SNI A must not be
  // resumed when connecting with SNI B, but it should still be available when
  // connecting to SNI A again.
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_0
      tls_maximum_protocol_version: TLSv1_2
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_0
      tls_maximum_protocol_version: TLSv1_2
  max_session_keys: 2
)EOF";

  // With SNI-scoped caching enabled by default, the B connection must not reuse
  // A's session, while the final A connection can resume from A's own bucket.
  testClientSessionResumptionSniSequence(server_ctx_yaml, client_ctx_yaml, {0, 0, 1}, version_);
}

TEST_P(SslSocketTest, ClientSessionCacheReusesAcrossSniWhenSniScopeDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.scope_upstream_tls_session_cache_by_sni", "false"}});

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_0
      tls_maximum_protocol_version: TLSv1_2
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_0
      tls_maximum_protocol_version: TLSv1_2
  max_session_keys: 2
)EOF";

  // The rollback path keeps the previous context-wide cache semantics: after
  // A learns a session, B can reuse it even though B sends a different SNI.
  testClientSessionResumptionSniSequence(server_ctx_yaml, client_ctx_yaml, {0, 1, 2}, version_);
}

// With TLS 1.3, the client caches the session tickets that the server sends after the handshake,
// and uses each one once.
TEST_P(SslSocketTest, ClientSessionCacheDoesNotReuseAcrossSniHandshakeTls13) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  // The server sends two session tickets per TLS 1.3 connection, so cache enough sessions to keep
  // A's tickets when B's are added.
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
  max_session_keys: 4
)EOF";

  testClientSessionResumptionSniSequence(server_ctx_yaml, client_ctx_yaml, {0, 0, 1}, version_);
}

TEST_P(SslSocketTest, ClientSessionCacheReusesAcrossSniWhenSniScopeDisabledTls13) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.scope_upstream_tls_session_cache_by_sni", "false"}});

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
  max_session_keys: 2
)EOF";

  testClientSessionResumptionSniSequence(server_ctx_yaml, client_ctx_yaml, {0, 1, 2}, version_);
}

// Test client session resumption using default settings (should be enabled).
TEST_P(SslSocketTest, ClientSessionResumptionDefault) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
)EOF";

  testClientSessionResumption(server_ctx_yaml, client_ctx_yaml, true, version_);
}

// Make sure client session resumption is not happening with TLS 1.0-1.2 when it's disabled.
TEST_P(SslSocketTest, ClientSessionResumptionDisabledTls12) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_0
      tls_maximum_protocol_version: TLSv1_2
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
  max_session_keys: 0
)EOF";

  testClientSessionResumption(server_ctx_yaml, client_ctx_yaml, false, version_);
}

// Test client session resumption with TLS 1.0-1.2.
TEST_P(SslSocketTest, ClientSessionResumptionEnabledTls12) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_0
      tls_maximum_protocol_version: TLSv1_2
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_0
      tls_maximum_protocol_version: TLSv1_2
  max_session_keys: 2
)EOF";

  testClientSessionResumption(server_ctx_yaml, client_ctx_yaml, true, version_);
}

// Make sure client session resumption is not happening with TLS 1.3 when it's disabled.
TEST_P(SslSocketTest, ClientSessionResumptionDisabledTls13) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
  max_session_keys: 0
)EOF";

  testClientSessionResumption(server_ctx_yaml, client_ctx_yaml, false, version_);
}

// Test client session resumption with TLS 1.3 (it's different than in older versions of TLS).
TEST_P(SslSocketTest, ClientSessionResumptionEnabledTls13) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_minimum_protocol_version: TLSv1_3
      tls_maximum_protocol_version: TLSv1_3
  max_session_keys: 2
)EOF";

  testClientSessionResumption(server_ctx_yaml, client_ctx_yaml, true, version_);
}

TEST_P(SslSocketTest, SslError) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/fake_ca_cert.pem"
      verify_certificate_hash: "7B:0C:3F:0D:97:0E:FC:16:70:11:7A:0C:35:75:54:6B:17:AB:CF:20:D8:AA:A0:ED:87:08:0F:FB:60:4C:40:77"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), tls_context);
  auto server_cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  ContextManagerImpl manager(factory_context_.serverFactoryContext());
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  Network::MockTcpListenerCallbacks callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      createListener(socket, callbacks, runtime_, listener_config, overload_state, *dispatcher_);

  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      Network::Test::createRawBufferSocket(), nullptr, nullptr);
  client_connection->connect();
  Buffer::OwnedImpl bad_data("bad_handshake_data");
  client_connection->write(bad_data, false);

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    server_connection = dispatcher_->createServerConnection(
        std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
        stream_info_);
    server_connection->addConnectionCallbacks(server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        client_connection->close(Network::ConnectionCloseType::NoFlush);
        dispatcher_->exit();
      });

  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(1UL, server_stats_store.counter("ssl.connection_error").value());
}

BORINGSSL_TEST_P(SslSocketTest, ProtocolVersions) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client.mutable_common_tls_context()->mutable_tls_params();

  // Note: There aren't any valid TLSv1.0 or TLSv1.1 cipher suites enabled by default,
  // so enable them to avoid false positives.
  client_params->add_cipher_suites("ECDHE-RSA-AES128-SHA");
  server_params->add_cipher_suites("ECDHE-RSA-AES128-SHA");
  updateFilterChain(tls_context, *filter_chain);

  // Connection using defaults (client & server) succeeds, negotiating TLSv1.3.
  TestUtilOptionsV2 tls_v1_3_test_options =
      createProtocolTestOptions(listener, client, version_, "TLSv1.3");
  testUtilV2(tls_v1_3_test_options);

  // Connection using defaults (client & server) succeeds, negotiating TLSv1.3,
  // even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(tls_v1_3_test_options);
  client.set_allow_renegotiation(false);

  TestUtilOptionsV2 tls_v1_2_test_options =
      createProtocolTestOptions(listener, client, version_, "TLSv1.2");

  TestUtilOptionsV2 error_test_options(listener, client, false, version_);
  error_test_options.setExpectedServerStats("ssl.connection_error")
      .setExpectedTransportFailureReasonContains("TLSV1_ALERT_PROTOCOL_VERSION");

  // Connection using TLSv1.0 (client) and defaults (server) fails.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  testUtilV2(error_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();

  // Connection using TLSv1.1 (client) and defaults (server) fails.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_1);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_1);
  testUtilV2(error_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();

  // Connection using TLSv1.2 (client) and defaults (server) succeeds.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  testUtilV2(tls_v1_2_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();

  // Connection using TLSv1.3 (client) and defaults (server) succeeds.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  testUtilV2(tls_v1_3_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();

  // Connection using TLSv1.0-1.3 (client) and defaults (server) succeeds.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  testUtilV2(tls_v1_3_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();

  // Connection using TLSv1.0 (client) and TLSv1.0-1.3 (server) succeeds.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 tls_v1_test_options =
      createProtocolTestOptions(listener, client, version_, "TLSv1");
  testUtilV2(tls_v1_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();

  // Connection using TLSv1.3 (client) and TLSv1.0-1.3 (server) succeeds.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(tls_v1_3_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();

  // Connection using defaults (client) and TLSv1.0 (server) fails.
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(error_test_options);

  // Connection using TLSv1.2 (client) and TLSv1.0 (server) fails.
  TestUtilOptionsV2 unsupported_protocol_test_options(listener, client, false, version_);
  unsupported_protocol_test_options.setExpectedServerStats("ssl.connection_error")
      .setExpectedTransportFailureReasonContains("UNSUPPORTED_PROTOCOL");
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  testUtilV2(unsupported_protocol_test_options);
  client_params->clear_tls_maximum_protocol_version();
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();

  // Connection using defaults (client) and TLSv1.1 (server) fails.
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_1);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_1);
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(error_test_options);
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();

  // Connection using defaults (client) and TLSv1.2 (server) succeeds.
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2);
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(tls_v1_2_test_options);
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();

  // Connection using defaults (client) and TLSv1.3 (server) succeeds.
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(tls_v1_3_test_options);
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();

  // Connection using defaults (client) and TLSv1.0-1.3 (server) succeeds.
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(tls_v1_3_test_options);
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();

  // Connection using TLSv1.0-TLSv1.3 (client) and TLSv1.0 (server) succeeds.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(tls_v1_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();

  // Connection using TLSv1.0-TLSv1.3 (client) and TLSv1.3 (server) succeeds.
  client_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_0);
  client_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_params->set_tls_minimum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  server_params->set_tls_maximum_protocol_version(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3);
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(tls_v1_3_test_options);
  client_params->clear_tls_minimum_protocol_version();
  client_params->clear_tls_maximum_protocol_version();
  server_params->clear_tls_minimum_protocol_version();
  server_params->clear_tls_maximum_protocol_version();
}

// The client defaults to a maximum version of TLS 1.3, which lets it use the default post-quantum
// key exchange. Disabling envoy.reloadable_features.default_client_tls_max_version_is_1_3 restores
// the previous client default of TLS 1.2.
BORINGSSL_TEST_P(SslSocketTest, DefaultClientMaxProtocolVersion) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  // Connection using defaults (client & server) negotiates TLSv1.3 with post-quantum key exchange.
  TestUtilOptionsV2 tls_v1_3_test_options =
      createProtocolTestOptions(listener, client, version_, "TLSv1.3");
  testUtilV2(tls_v1_3_test_options.setExpectedTlsGroup("X25519MLKEM768"));

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.default_client_tls_max_version_is_1_3", "false"}});

  // Connection using defaults (client & server) negotiates TLSv1.2, which doesn't support
  // post-quantum key exchange.
  TestUtilOptionsV2 tls_v1_2_test_options =
      createProtocolTestOptions(listener, client, version_, "TLSv1.2");
  testUtilV2(tls_v1_2_test_options.setExpectedTlsGroup(FIPS_mode() ? "P-256" : "X25519"));

  // Connection using defaults (client) and TLSv1.3 (server) fails.
  server_params->set_tls_minimum_protocol_version(TlsParameters::TLSv1_3);
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 error_test_options(listener, client, false, version_);
  testUtilV2(error_test_options.setExpectedServerStats("ssl.connection_error")
                 .setExpectedTransportFailureReasonContains("TLSV1_ALERT_PROTOCOL_VERSION"));

  // Connection using TLSv1.3 (client) and TLSv1.3 (server) succeeds.
  client.mutable_common_tls_context()->mutable_tls_params()->set_tls_maximum_protocol_version(
      TlsParameters::TLSv1_3);
  testUtilV2(tls_v1_3_test_options);
}

// With TLS 1.2, the groups that a client offers are also the curves that it accepts in the key of
// an ECDSA server certificate. The default curves include P-384, so a client with the default
// curves connects to a server whose only certificate has an ECDSA P-384 key, and the key exchange
// still uses the group that the server prefers. With
// envoy.reloadable_features.p384_default_ecdh_curves disabled, the client doesn't offer P-384 and
// the server has no certificate that it can use.
BORINGSSL_TEST_P(SslSocketTest, DefaultClientCurvesAllowEcdsaP384ServerCertificate) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p384_cert.pem"));
  server_cert->mutable_private_key()->set_filename(TestEnvironment::substitute(
      "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p384_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  server_params->set_tls_maximum_protocol_version(TlsParameters::TLSv1_2);
  server_params->add_ecdh_curves("P-256");
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  TestUtilOptionsV2 test_options = createProtocolTestOptions(listener, client, version_, "TLSv1.2");
  testUtilV2(test_options.setExpectedTlsGroup("P-256"));

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.p384_default_ecdh_curves", "false"}});

  TestUtilOptionsV2 error_test_options(listener, client, false, version_);
  testUtilV2(error_test_options.setExpectedServerStats("ssl.connection_error")
                 .setExpectedTransportFailureReasonContains("HANDSHAKE_FAILURE_ON_CLIENT_HELLO"));
}

// The default curves of a server include P-384, so a client that only offers P-384 can negotiate a
// key exchange. With envoy.reloadable_features.p384_default_ecdh_curves disabled, the two sides
// have no group in common.
TEST_P(SslSocketTest, DefaultServerCurvesAllowP384OnlyClient) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  client.mutable_common_tls_context()->mutable_tls_params()->add_ecdh_curves("P-384");

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  const std::string stats = "ssl.curves.P-384";
  test_options.setExpectedServerStats(stats).setExpectedClientStats(stats);
  test_options.setExpectedTlsGroup("P-384");
  testUtilV2(test_options);

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.p384_default_ecdh_curves", "false"}});

  TestUtilOptionsV2 error_test_options(listener, client, false, version_);
  testUtilV2(error_test_options.setExpectedServerStats("ssl.connection_error"));
}

TEST_P(SslSocketTest, ALPN) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext* server_ctx =
      tls_context.mutable_common_tls_context();
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext* client_ctx =
      client.mutable_common_tls_context();

  // Connection using defaults (client & server) succeeds, no ALPN is negotiated.
  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options);

  // Connection using defaults (client & server) succeeds, no ALPN is negotiated,
  // even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
  client.set_allow_renegotiation(false);

  // Client connects without ALPN to a server with "test" ALPN, no ALPN is negotiated.
  server_ctx->add_alpn_protocols("test");
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(test_options);
  server_ctx->clear_alpn_protocols();

  // Client connects with "test" ALPN to a server without ALPN, no ALPN is negotiated.
  client_ctx->add_alpn_protocols("test");
  testUtilV2(test_options);

  client_ctx->clear_alpn_protocols();

  // Client connects with "test" ALPN to a server with "test" ALPN, "test" ALPN is negotiated.
  client_ctx->add_alpn_protocols("test");
  server_ctx->add_alpn_protocols("test");
  updateFilterChain(tls_context, *filter_chain);
  test_options.setExpectedALPNProtocol("test");
  testUtilV2(test_options);
  test_options.setExpectedALPNProtocol("");
  client_ctx->clear_alpn_protocols();
  server_ctx->clear_alpn_protocols();

  // Client connects with "test" ALPN to a server with "test" ALPN, "test" ALPN is negotiated,
  // even with client renegotiation.
  client.set_allow_renegotiation(true);
  client_ctx->add_alpn_protocols("test");
  server_ctx->add_alpn_protocols("test");
  updateFilterChain(tls_context, *filter_chain);
  test_options.setExpectedALPNProtocol("test");
  testUtilV2(test_options);
  test_options.setExpectedALPNProtocol("");
  client.set_allow_renegotiation(false);
  client_ctx->clear_alpn_protocols();
  server_ctx->clear_alpn_protocols();

  // Client connects with "test" ALPN to a server with "test2" ALPN, no ALPN is negotiated.
  client_ctx->add_alpn_protocols("test");
  server_ctx->add_alpn_protocols("test2");
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(test_options);
  client_ctx->clear_alpn_protocols();
  server_ctx->clear_alpn_protocols();

  // Client attempts to configure ALPN that is too large.
  client_ctx->add_alpn_protocols(std::string(100000, 'a'));
  EXPECT_THROW_WITH_MESSAGE(testUtilV2(test_options), EnvoyException,
                            "Invalid ALPN protocol string");
}

TEST_P(SslSocketTest, CipherSuites) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client.mutable_common_tls_context()->mutable_tls_params();
  // cipher_suites only applies to TLS 1.2.
  client_params->set_tls_maximum_protocol_version(TlsParameters::TLSv1_2);

  // Connection using defaults (client & server) succeeds.
  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options);

  // Connection using defaults (client & server) succeeds, even with client renegotiation.
  client.set_allow_renegotiation(true);
  testUtilV2(test_options);
  client.set_allow_renegotiation(false);

  // Client connects with one of the supported cipher suites, connection succeeds.
  std::string common_cipher_suite = "ECDHE-RSA-CHACHA20-POLY1305";
  client_params->add_cipher_suites(common_cipher_suite);
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  server_params->add_cipher_suites(common_cipher_suite);
  server_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 cipher_test_options(listener, client, true, version_);
  cipher_test_options.setExpectedCiphersuite(common_cipher_suite);
  std::string stats = "ssl.ciphers." + common_cipher_suite;
  cipher_test_options.setExpectedServerStats(stats).setExpectedClientStats(stats);
  testUtilV2(cipher_test_options);
  client_params->clear_cipher_suites();
  server_params->clear_cipher_suites();

  // Client connects with unsupported cipher suite, connection fails.
  client_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
  client_params->add_cipher_suites("ECDHE-ECDSA-AES128-SHA");
  client_params->add_cipher_suites("ECDHE-RSA-AES128-SHA");
  client_params->add_cipher_suites("AES128-SHA");
  client_params->add_cipher_suites("AES128-GCM-SHA256");
  client_params->add_cipher_suites("ECDHE-ECDSA-AES256-SHA");
  client_params->add_cipher_suites("ECDHE-RSA-AES256-SHA");
  client_params->add_cipher_suites("AES256-SHA");
  client_params->add_cipher_suites("AES256-GCM-SHA384");
  server_params->add_cipher_suites("ECDHE-RSA-CHACHA20-POLY1305");
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 error_test_options(listener, client, false, version_);
  error_test_options.setExpectedServerStats("ssl.connection_error");
  testUtilV2(error_test_options);
  client_params->clear_cipher_suites();
  server_params->clear_cipher_suites();

  // Client connects to a server offering only deprecated cipher suites, connection fails.
  server_params->add_cipher_suites("ECDHE-RSA-AES128-SHA");
  updateFilterChain(tls_context, *filter_chain);
  error_test_options.setExpectedServerStats("ssl.connection_error");
  testUtilV2(error_test_options);
  server_params->clear_cipher_suites();
  updateFilterChain(tls_context, *filter_chain);
  // Verify that ECDHE-RSA-CHACHA20-POLY1305 is not offered by default in FIPS builds.
  client_params->add_cipher_suites(common_cipher_suite);
  if (FIPS_mode()) {
    testUtilV2(error_test_options);
  } else {
    testUtilV2(cipher_test_options);
  }
  client_params->clear_cipher_suites();
}

TEST_P(SslSocketTest, CipherSuitesWithPolicy) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client.mutable_common_tls_context()->mutable_tls_params();
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();

  // cipher_suites only applies to TLS 1.2.
  client_params->set_tls_maximum_protocol_version(TlsParameters::TLSv1_2);

  // Connection using a common cipher (client & server) succeeds.
  client_params->clear_cipher_suites();
  client_params->add_cipher_suites("ECDHE-RSA-CHACHA20-POLY1305");
  server_params->clear_cipher_suites();
  server_params->add_cipher_suites("ECDHE-RSA-CHACHA20-POLY1305");
  server_params->add_cipher_suites("AES256-GCM-SHA384");
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options);

  // Client connects with an unsupported client cipher suite for a server policy, connection fails.
  server_params->add_compliance_policies(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::FIPS_202205);
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 error_test_options(listener, client, false, version_);
  error_test_options.setExpectedServerStats("ssl.connection_error");
  testUtilV2(error_test_options);
}

BORINGSSL_TEST_P(SslSocketTest, CipherSuitesWithCNSA2Policy) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client.mutable_common_tls_context()->mutable_tls_params();
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();

  // cipher_suites only applies to TLS 1.2.
  client_params->set_tls_maximum_protocol_version(TlsParameters::TLSv1_2);

  // Connection using a common cipher (client & server) succeeds.
  client_params->clear_cipher_suites();
  client_params->add_cipher_suites("ECDHE-RSA-CHACHA20-POLY1305");
  server_params->clear_cipher_suites();
  server_params->add_cipher_suites("ECDHE-RSA-CHACHA20-POLY1305");
  server_params->add_cipher_suites("AES256-GCM-SHA384");
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options);

  // Client connects with an unsupported client cipher suite for a server policy, connection fails.
  server_params->add_compliance_policies(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::CNSA2_202603);
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 error_test_options(listener, client, false, version_);
  error_test_options.setExpectedServerStats("ssl.connection_error");
  testUtilV2(error_test_options);
}

BORINGSSL_TEST_P(SslSocketTest, CipherSuitesWithCNSA1Policy) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;

  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client.mutable_common_tls_context()->mutable_tls_params();
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();

  // cipher_suites only applies to TLS 1.2.
  client_params->set_tls_maximum_protocol_version(TlsParameters::TLSv1_2);

  // Connection using a common cipher (client & server) succeeds.
  client_params->clear_cipher_suites();
  client_params->add_cipher_suites("ECDHE-RSA-CHACHA20-POLY1305");
  server_params->clear_cipher_suites();
  server_params->add_cipher_suites("ECDHE-RSA-CHACHA20-POLY1305");
  server_params->add_cipher_suites("AES256-GCM-SHA384");
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options);

  // Client connects with an unsupported client cipher suite for a server policy, connection fails.
  server_params->add_compliance_policies(
      envoy::extensions::transport_sockets::tls::v3::TlsParameters::CNSA1_202603);
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 error_test_options(listener, client, false, version_);
  error_test_options.setExpectedServerStats("ssl.connection_error");
  testUtilV2(error_test_options);
}

TEST_P(SslSocketTest, EcdhCurves) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client.mutable_common_tls_context()->mutable_tls_params();

  for (const auto tls_version : {TlsParameters::TLSv1_2, TlsParameters::TLSv1_3}) {
    SCOPED_TRACE(TlsParameters::TlsProtocol_Name(tls_version));
    client_params->set_tls_minimum_protocol_version(tls_version);
    client_params->set_tls_maximum_protocol_version(tls_version);
    updateFilterChain(tls_context, *filter_chain);

    // Connection using defaults (client & server) succeeds.
    TestUtilOptionsV2 test_options(listener, client, true, version_);
    testUtilV2(test_options);

    // Connection using defaults (client & server) succeeds, even with client renegotiation.
    client.set_allow_renegotiation(true);
    testUtilV2(test_options);
    client.set_allow_renegotiation(false);

    // Client connects with one of the supported ECDH curves, connection succeeds.
    client_params->add_ecdh_curves("X25519");
    server_params->add_ecdh_curves("X25519");
    server_params->add_ecdh_curves("P-256");
    server_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
    updateFilterChain(tls_context, *filter_chain);
    TestUtilOptionsV2 ecdh_curves_test_options(listener, client, true, version_);
    std::string stats = "ssl.curves.X25519";
    ecdh_curves_test_options.setExpectedServerStats(stats).setExpectedClientStats(stats);
    ecdh_curves_test_options.setExpectedTlsGroup("X25519");
    testUtilV2(ecdh_curves_test_options);
    client_params->clear_ecdh_curves();
    server_params->clear_ecdh_curves();
    server_params->clear_cipher_suites();

    // Client connects with unsupported ECDH curve, connection fails.
    client_params->add_ecdh_curves("X25519");
    server_params->add_ecdh_curves("P-256");
    server_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
    updateFilterChain(tls_context, *filter_chain);
    TestUtilOptionsV2 error_test_options(listener, client, false, version_);
    error_test_options.setExpectedServerStats("ssl.connection_error");
    testUtilV2(error_test_options);

    client_params->clear_ecdh_curves();
    server_params->clear_ecdh_curves();
    server_params->clear_cipher_suites();

    // Verify that X25519 is not offered by default in FIPS builds.
    client_params->add_ecdh_curves("X25519");
    server_params->add_cipher_suites("ECDHE-RSA-AES128-GCM-SHA256");
    updateFilterChain(tls_context, *filter_chain);
    if (FIPS_mode()) {
      testUtilV2(error_test_options);
    } else {
      testUtilV2(ecdh_curves_test_options);
    }
    client_params->clear_ecdh_curves();
    server_params->clear_cipher_suites();
  }
}

// A TLS 1.3 handshake needs a HelloRetryRequest when the client's first ClientHello has no key
// share for the curve that the server picks. The client only sends a key share for its first curve
// here, so a server that prefers the second curve asks for another one. Both sides count the retry
// by the curve that was negotiated, and nothing else under ssl.hello_retry_requests. OpenSSL
// doesn't tell whether a handshake used a HelloRetryRequest.
BORINGSSL_TEST_P(SslSocketTest, HelloRetryRequestStats) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* server_params =
      tls_context.mutable_common_tls_context()->mutable_tls_params();
  server_params->add_ecdh_curves("P-384");
  server_params->add_ecdh_curves("P-256");
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  envoy::extensions::transport_sockets::tls::v3::TlsParameters* client_params =
      client.mutable_common_tls_context()->mutable_tls_params();
  client_params->add_ecdh_curves("P-256");
  client_params->add_ecdh_curves("P-384");

  // The client sends a P-256 key share, and the server, which prefers P-384, asks for a P-384 one.
  const std::string hello_retry_requests = "ssl.hello_retry_requests.";
  TestUtilOptionsV2 retry_test_options(listener, client, true, version_);
  retry_test_options.setClientTlsVersion(TlsParameters::TLSv1_3)
      .setExpectedTlsGroup("P-384")
      .setExpectedServerStats("ssl.hello_retry_requests.P-384")
      .setExpectedClientStats("ssl.hello_retry_requests.P-384")
      .setExpectedStatPrefixSum(hello_retry_requests, 1);
  testUtilV2(retry_test_options);

  // TLS 1.2 has no key shares, so the server's choice needs no retry.
  TestUtilOptionsV2 tls12_test_options(listener, client, true, version_);
  tls12_test_options.setClientTlsVersion(TlsParameters::TLSv1_2)
      .setExpectedTlsGroup("P-384")
      .setExpectedServerStats("ssl.curves.P-384")
      .setExpectedStatPrefixSum(hello_retry_requests, 0);
  testUtilV2(tls12_test_options);

  // When the server prefers the client's first curve, the client's key share matches.
  server_params->clear_ecdh_curves();
  server_params->add_ecdh_curves("P-256");
  server_params->add_ecdh_curves("P-384");
  updateFilterChain(tls_context, *filter_chain);
  TestUtilOptionsV2 match_test_options(listener, client, true, version_);
  match_test_options.setClientTlsVersion(TlsParameters::TLSv1_3)
      .setExpectedTlsGroup("P-256")
      .setExpectedServerStats("ssl.curves.P-256")
      .setExpectedStatPrefixSum(hello_retry_requests, 0);
  testUtilV2(match_test_options);
}

TEST_P(SslSocketTest, SignatureAlgorithms) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::CertificateValidationContext*
      server_validation_ctx =
          tls_context.mutable_common_tls_context()->mutable_validation_context();

  server_validation_ctx->mutable_trusted_ca()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"));
  // Server ECDSA certificate.
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir "
                                  "}}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  // Client RSA certificate.
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* client_cert =
      client.mutable_common_tls_context()->add_tls_certificates();
  client_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"));
  client_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"));

  for (const auto tls_version : {TlsParameters::TLSv1_2, TlsParameters::TLSv1_3}) {
    SCOPED_TRACE(TlsParameters::TlsProtocol_Name(tls_version));
    // Connection using defaults (client & server) succeeds.
    TestUtilOptionsV2 algorithm_test_options(listener, client, true, version_);
    algorithm_test_options.setClientTlsVersion(tls_version)
        .setExpectedClientCertUri("spiffe://lyft.com/test-team")
        .setExpectedServerStats("ssl.sigalgs.rsa_pss_rsae_sha256")
        .setExpectedClientStats("ssl.sigalgs.ecdsa_secp256r1_sha256");
    testUtilV2(algorithm_test_options);

    TestUtilOptionsV2 local_sigalgs_test_options(listener, client, true, version_);
    local_sigalgs_test_options.setClientTlsVersion(tls_version)
        .setExpectedClientCertUri("spiffe://lyft.com/test-team")
        .setExpectedServerStats("ssl.local_sigalgs.ecdsa_secp256r1_sha256")
        .setExpectedClientStats("ssl.local_sigalgs.rsa_pss_rsae_sha256");
    testUtilV2(local_sigalgs_test_options);

    // Connection using defaults (client & server) succeeds, even with client renegotiation.
    client.set_allow_renegotiation(true);
    testUtilV2(algorithm_test_options);
    client.set_allow_renegotiation(false);
  }
}

TEST_P(SslSocketTest, SetSignatureAlgorithms) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      signature_algorithms:
      - rsa_pss_rsae_sha256
      - ecdsa_secp256r1_sha256
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      *ServerContextConfigImpl::create(server_tls_context, factory_context_, {}, false);
  ContextManagerImpl manager(factory_context_.serverFactoryContext());
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                                   *server_stats_store.rootScope());

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  Network::MockTcpListenerCallbacks callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener =
      createListener(socket, callbacks, runtime_, listener_config, overload_state, *dispatcher_);

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      signature_algorithms:
      - rsa_pkcs1_sha256
      - rsa_pss_rsae_sha256
      - ecdsa_secp256r1_sha256
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  Stats::TestUtil::TestStore client_stats_store;
  auto ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                            *client_stats_store.rootScope());
  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      socket->connectionInfoProvider().localAddress(), Network::Address::InstanceConstSharedPtr(),
      ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

  // Verify that server sent configured signature algorithms.
  const SslHandshakerImpl* client_socket =
      dynamic_cast<const SslHandshakerImpl*>(client_connection->ssl().get());
  SSL_set_cert_cb(
      client_socket->ssl(),
      [](SSL* ssl, void*) -> int {
        const uint16_t* peer_sigalgs;
        size_t num_peer_sigalgs = SSL_get0_peer_verify_algorithms(ssl, &peer_sigalgs);
        EXPECT_EQ(2, num_peer_sigalgs);
        EXPECT_EQ(SSL_SIGN_RSA_PSS_RSAE_SHA256, peer_sigalgs[0]);
        EXPECT_EQ(SSL_SIGN_ECDSA_SECP256R1_SHA256, peer_sigalgs[1]);
        return 1;
      },
      nullptr);

  client_connection->connect();

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  EXPECT_CALL(callbacks, onAccept_(_)).WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
    server_connection = dispatcher_->createServerConnection(
        std::move(socket), server_ssl_socket_factory->createDownstreamTransportSocket(),
        stream_info_);

    // Verify that client sent configured signature algorithms.
    const SslHandshakerImpl* server_socket =
        dynamic_cast<const SslHandshakerImpl*>(server_connection->ssl().get());
    SSL_set_cert_cb(
        server_socket->ssl(),
        [](SSL* ssl, void*) -> int {
          const uint16_t* peer_sigalgs;
          size_t num_peer_sigalgs = SSL_get0_peer_verify_algorithms(ssl, &peer_sigalgs);
          EXPECT_EQ(3, num_peer_sigalgs);
          EXPECT_EQ(SSL_SIGN_RSA_PKCS1_SHA256, peer_sigalgs[0]);
          EXPECT_EQ(SSL_SIGN_RSA_PSS_RSAE_SHA256, peer_sigalgs[1]);
          EXPECT_EQ(SSL_SIGN_ECDSA_SECP256R1_SHA256, peer_sigalgs[2]);
          return 1;
        },
        nullptr);

    server_connection->addConnectionCallbacks(server_connection_callbacks);
  });
  EXPECT_CALL(callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        server_connection->close(Network::ConnectionCloseType::NoFlush);
        client_connection->close(Network::ConnectionCloseType::NoFlush);
        dispatcher_->exit();
      });
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));

  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(1UL, server_stats_store.counter("ssl.handshake").value());
}

TEST_P(SslSocketTest, SetSignatureAlgorithmsFailure) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      signature_algorithms:
      - invalid_sigalg_name
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      signature_algorithms:
      - invalid_sigalg_name
)EOF";

  TestUtilOptions options(client_ctx_yaml, server_ctx_yaml, false, version_);
  EXPECT_THROW_WITH_MESSAGE(testUtil(options), EnvoyException,
                            "Failed to initialize TLS signature algorithms invalid_sigalg_name");
}

TEST_P(SslSocketTest, RevokedCertificate) {

  const std::string server_ctx_yaml = R"EOF(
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

  // This should fail, since the certificate has been revoked.
  const std::string revoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
)EOF";

  TestUtilOptions revoked_test_options(revoked_client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(revoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
                                 .setExpectedVerifyErrorCode(X509_V_ERR_CERT_REVOKED));

  // This should succeed, since the cert isn't revoked.
  const std::string successful_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns2_key.pem"
)EOF";

  TestUtilOptions successful_test_options(successful_client_ctx_yaml, server_ctx_yaml, true,
                                          version_);
  testUtil(successful_test_options.setExpectedSerialNumber(TEST_SAN_DNS2_CERT_SERIAL));
}

TEST_P(SslSocketTest, RevokedCertificateCRLInTrustedCA) {

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert_with_crl.pem"
)EOF";

  // This should fail, since the certificate has been revoked.
  const std::string revoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
)EOF";

  TestUtilOptions revoked_test_options(revoked_client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtilClientCertRejected(revoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
                                 .setExpectedVerifyErrorCode(X509_V_ERR_CERT_REVOKED));

  // This should succeed, since the cert isn't revoked.
  const std::string successful_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns2_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns2_key.pem"
)EOF";
  TestUtilOptions successful_test_options(successful_client_ctx_yaml, server_ctx_yaml, true,
                                          version_);
  testUtil(successful_test_options.setExpectedSerialNumber(TEST_SAN_DNS2_CERT_SERIAL));
}

TEST_P(SslSocketTest, RevokedIntermediateCertificate) {

  // This should succeed, since the crl chain is complete.
  //
  // Trust chain contains:
  //  - Root authority certificate (i.e., ca_cert.pem)
  //  - Intermediate authority certificate (i.e., intermediate_ca_cert.pem)
  //  - End-entity certificate (i.e. san_dns*_cert.pem)
  //
  // Certificate revocation list contains:
  //  - Root authority certificate revocation list (i.e., ca_cert.crl)
  //  - Intermediate authority certificate revocation list (i.e., intermediate_ca_cert.crl)
  const std::string complete_server_ctx_yaml = R"EOF(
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
        filename: "{{ test_rundir }}/test/common/tls/test_data/intermediate_ca_cert_chain.crl"
)EOF";

  // This should fail, since the crl chain is incomplete.
  //
  // Trust chain contains:
  //  - Root authority certificate (i.e., ca_cert.pem)
  //  - Intermediate authority certificate (i.e., intermediate_ca_cert.pem)
  //  - End-entity certificate (i.e. san_dns*_cert.pem)
  //
  // Certificate revocation list contains:
  //  - Root authority certificate revocation list (i.e., ca_cert.crl)
  //
  // Certificate revocation list omits:
  //  - Root authority certificate revocation list (i.e., ca_cert.crl)
  const std::string incomplete_server_ctx_yaml = R"EOF(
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
        filename: "{{ test_rundir }}/test/common/tls/test_data/intermediate_ca_cert.crl"
)EOF";

  // This should fail, since the certificate has been revoked.
  const std::string revoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
)EOF";

  // This should succeed, since the certificate has not been revoked.
  const std::string unrevoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns4_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns4_key.pem"
)EOF";

  // Ensure that incomplete crl chains fail with revoked certificates.
  TestUtilOptions incomplete_revoked_test_options(revoked_client_ctx_yaml,
                                                  incomplete_server_ctx_yaml, false, version_);
  testUtilClientCertRejected(
      incomplete_revoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(X509_V_ERR_CERT_REVOKED));

  // Ensure that incomplete crl chains fail with unrevoked certificates.
  TestUtilOptions incomplete_unrevoked_test_options(unrevoked_client_ctx_yaml,
                                                    incomplete_server_ctx_yaml, false, version_);
  testUtilClientCertRejected(
      incomplete_unrevoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(X509_V_ERR_UNABLE_TO_GET_CRL));

  // Ensure that complete crl chains fail with revoked certificates.
  TestUtilOptions complete_revoked_test_options(revoked_client_ctx_yaml, complete_server_ctx_yaml,
                                                false, version_);
  testUtilClientCertRejected(
      complete_revoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(X509_V_ERR_CERT_REVOKED));

  // Ensure that complete crl chains succeed with unrevoked certificates.
  TestUtilOptions complete_unrevoked_test_options(unrevoked_client_ctx_yaml,
                                                  complete_server_ctx_yaml, true, version_);
  testUtil(complete_unrevoked_test_options.setExpectedSerialNumber(TEST_SAN_DNS4_CERT_SERIAL));
}

TEST_P(SslSocketTest, RevokedIntermediateCertificateCRLInTrustedCA) {

  // This should succeed, since the crl chain is complete.
  //
  // Trust chain contains:
  //  - Root authority certificate (i.e., ca_cert.pem)
  //  - Root authority certificate revocation list (i.e., ca_cert.crl)
  //  - Intermediate authority certificate (i.e., intermediate_ca_cert.pem)
  //  - Intermediate authority certificate revocation list (i.e., intermediate_ca_cert.crl)
  const std::string complete_server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert_with_both_crls.pem"
)EOF";

  // This should fail, since the crl chain is incomplete.
  //
  // Trust chain contains:
  //  - Root authority certificate (i.e., ca_cert.pem)
  //  - Intermediate authority certificate (i.e., intermediate_ca_cert.pem)
  //  - Intermediate authority certificate revocation list (i.e., intermediate_ca_cert.crl)
  //
  // Trust chain omits:
  //  - Root authority certificate revocation list (i.e., ca_cert.crl)
  const std::string incomplete_server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert_with_intermediate_crl.pem"
)EOF";

  // This should fail, since the certificate has been revoked.
  const std::string revoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
)EOF";

  // This should succeed, since the certificate has not been revoked.
  const std::string unrevoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns4_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns4_key.pem"
)EOF";

  // Ensure that incomplete crl chains fail with revoked certificates.
  TestUtilOptions incomplete_revoked_test_options(revoked_client_ctx_yaml,
                                                  incomplete_server_ctx_yaml, false, version_);
  testUtilClientCertRejected(
      incomplete_revoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(X509_V_ERR_CERT_REVOKED));

  // Ensure that incomplete crl chains fail with unrevoked certificates.
  TestUtilOptions incomplete_unrevoked_test_options(unrevoked_client_ctx_yaml,
                                                    incomplete_server_ctx_yaml, false, version_);
  testUtilClientCertRejected(
      incomplete_unrevoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(X509_V_ERR_UNABLE_TO_GET_CRL));

  // Ensure that complete crl chains fail with revoked certificates.
  TestUtilOptions complete_revoked_test_options(revoked_client_ctx_yaml, complete_server_ctx_yaml,
                                                false, version_);
  testUtilClientCertRejected(
      complete_revoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(X509_V_ERR_CERT_REVOKED));

  // Ensure that complete crl chains succeed with unrevoked certificates.
  TestUtilOptions complete_unrevoked_test_options(unrevoked_client_ctx_yaml,
                                                  complete_server_ctx_yaml, true, version_);
  testUtil(complete_unrevoked_test_options.setExpectedSerialNumber(TEST_SAN_DNS4_CERT_SERIAL));
}

TEST_P(SslSocketTest, NotRevokedLeafCertificateOnlyLeafCRLValidation) {
  // The test checks that revoked certificate will makes the validation success even if we set
  // only_verify_leaf_cert_crl to true.
  //
  // Trust chain contains:
  //  - Root authority certificate (i.e., ca_cert.pem)
  //  - Intermediate authority certificate (i.e., intermediate_ca_cert.pem)
  //  - Intermediate authority certificate revocation list (i.e., intermediate_ca_cert.crl)
  //
  // Trust chain omits (But this test will succeed):
  //  - Root authority certificate revocation list (i.e., ca_cert.crl)
  const std::string incomplete_server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert_with_intermediate_crl.pem"
      only_verify_leaf_cert_crl: true
)EOF";

  // This should succeed, since the certificate has not been revoked.
  const std::string unrevoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns4_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns4_key.pem"
)EOF";

  TestUtilOptions complete_unrevoked_test_options(unrevoked_client_ctx_yaml,
                                                  incomplete_server_ctx_yaml, true, version_);
  testUtil(complete_unrevoked_test_options.setExpectedSerialNumber(TEST_SAN_DNS4_CERT_SERIAL));
}

TEST_P(SslSocketTest, RevokedLeafCertificateOnlyLeafCRLValidation) {
  // The test checks that revoked certificate will makes the validation fails even if we set
  // only_verify_leaf_cert_crl to true.
  //
  // Trust chain contains:
  //  - Root authority certificate (i.e., ca_cert.pem)
  //  - Intermediate authority certificate (i.e., intermediate_ca_cert.pem)
  //  - Intermediate authority certificate revocation list (i.e., intermediate_ca_cert.crl)
  //
  // Trust chain omits (But this test will succeed):
  //  - Root authority certificate revocation list (i.e., ca_cert.crl)
  const std::string incomplete_server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert_with_intermediate_crl.pem"
      only_verify_leaf_cert_crl: true
)EOF";

  // This should fail, since the certificate has been revoked.
  const std::string revoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
)EOF";

  TestUtilOptions complete_revoked_test_options(revoked_client_ctx_yaml, incomplete_server_ctx_yaml,
                                                false, version_);
  testUtilClientCertRejected(
      complete_revoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
          .setExpectedVerifyErrorCode(X509_V_ERR_CERT_REVOKED));
}

TEST_P(SslSocketTest, GetRequestedServerName) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  client.set_sni("lyft.com");

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedRequestedServerName("lyft.com"));
}

TEST_P(SslSocketTest, OverrideRequestedServerName) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  client.set_sni("lyft.com");

  Network::TransportSocketOptionsConstSharedPtr transport_socket_options(
      new Network::TransportSocketOptionsImpl("example.com"));

  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedRequestedServerName("example.com")
                 .setTransportSocketOptions(transport_socket_options));
}

TEST_P(SslSocketTest, OverrideRequestedServerNameWithoutSniInUpstreamTlsContext) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  updateFilterChain(tls_context, *filter_chain);

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;

  Network::TransportSocketOptionsConstSharedPtr transport_socket_options(
      new Network::TransportSocketOptionsImpl("example.com"));
  TestUtilOptionsV2 test_options(listener, client, true, version_);
  testUtilV2(test_options.setExpectedRequestedServerName("example.com")
                 .setTransportSocketOptions(transport_socket_options));
}

TEST_P(SslSocketTest, OverrideApplicationProtocols) {
  envoy::config::listener::v3::Listener listener;
  envoy::config::listener::v3::FilterChain* filter_chain = listener.add_filter_chains();
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  envoy::extensions::transport_sockets::tls::v3::TlsCertificate* server_cert =
      tls_context.mutable_common_tls_context()->add_tls_certificates();

  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client;
  TestUtilOptionsV2 test_options(listener, client, true, version_);

  // Client connects without ALPN to a server with "test" ALPN, no ALPN is negotiated.
  envoy::extensions::transport_sockets::tls::v3::CommonTlsContext* server_ctx =
      tls_context.mutable_common_tls_context();
  server_ctx->add_alpn_protocols("test");
  updateFilterChain(tls_context, *filter_chain);
  testUtilV2(test_options);
  server_ctx->clear_alpn_protocols();
  // Override client side ALPN, "test" ALPN is used.
  server_ctx->add_alpn_protocols("test");
  updateFilterChain(tls_context, *filter_chain);
  auto transport_socket_options = std::make_shared<Network::TransportSocketOptionsImpl>(
      "", std::vector<std::string>{}, std::vector<std::string>{"foo", "test", "bar"});

  testUtilV2(test_options.setExpectedALPNProtocol("test").setTransportSocketOptions(
      transport_socket_options));

  // Set fallback ALPN on the client side ALPN, "test" ALPN is used since no ALPN is specified
  // in the config.
  server_ctx->add_alpn_protocols("test");
  transport_socket_options = std::make_shared<Network::TransportSocketOptionsImpl>(
      "", std::vector<std::string>{}, std::vector<std::string>{}, std::vector<std::string>{"test"});
  testUtilV2(test_options.setExpectedALPNProtocol("test").setTransportSocketOptions(
      transport_socket_options));

  // With multiple fallbacks specified, a single match will match.
  transport_socket_options = std::make_shared<Network::TransportSocketOptionsImpl>(
      "", std::vector<std::string>{}, std::vector<std::string>{},
      std::vector<std::string>{"foo", "test"});
  testUtilV2(test_options.setExpectedALPNProtocol("test").setTransportSocketOptions(
      transport_socket_options));

  // With multiple matching fallbacks specified, a single match will match.
  server_ctx->add_alpn_protocols("foo");
  transport_socket_options = std::make_shared<Network::TransportSocketOptionsImpl>(
      "", std::vector<std::string>{}, std::vector<std::string>{},
      std::vector<std::string>{"foo", "test"});
  testUtilV2(test_options.setExpectedALPNProtocol("test").setTransportSocketOptions(
      transport_socket_options));

  // Update the client TLS config to specify ALPN. The fallback value should no longer be used.
  // Note that the server prefers "test" over "bar", but since the client only configures "bar",
  // the resulting ALPN will be "bar" even though "test" is included in the fallback.
  server_ctx->add_alpn_protocols("bar");
  updateFilterChain(tls_context, *filter_chain);
  client.mutable_common_tls_context()->add_alpn_protocols("bar");
  testUtilV2(test_options.setExpectedALPNProtocol("bar").setTransportSocketOptions(
      transport_socket_options));
}

// Validate that if downstream secrets are not yet downloaded from SDS server, Envoy creates
// NotReadySslSocket object to handle downstream connection.
TEST_P(SslSocketTest, DownstreamNotReadySslSocket) {
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  NiceMock<Init::MockManager> init_manager;
  NiceMock<Event::MockDispatcher> dispatcher;

  EXPECT_CALL(factory_context_.server_context_, localInfo()).WillOnce(ReturnRef(local_info));
  EXPECT_CALL(factory_context_.server_context_, mainThreadDispatcher())
      .WillRepeatedly(ReturnRef(dispatcher));
  EXPECT_CALL(factory_context_, initManager()).WillRepeatedly(ReturnRef(init_manager));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
  auto sds_secret_configs =
      tls_context.mutable_common_tls_context()->mutable_tls_certificate_sds_secret_configs()->Add();
  sds_secret_configs->set_name("abc.com");
  sds_secret_configs->mutable_sds_config();
  auto server_cfg = *ServerContextConfigImpl::create(tls_context, factory_context_, {}, false);
  EXPECT_TRUE(server_cfg->tlsCertificates().empty());
  EXPECT_FALSE(server_cfg->isReady());

  ContextManagerImpl manager(factory_context_.serverFactoryContext());
  auto server_ssl_socket_factory = *ServerSslSocketFactory::create(
      std::move(server_cfg), manager, *factory_context_.store_.rootScope());
  auto transport_socket = server_ssl_socket_factory->createDownstreamTransportSocket();
  EXPECT_FALSE(transport_socket->startSecureTransport());                                  // Noop
  transport_socket->configureInitialCongestionWindow(200, std::chrono::microseconds(223)); // Noop
  EXPECT_EQ(EMPTY_STRING, transport_socket->protocol());
  EXPECT_EQ(nullptr, transport_socket->ssl());
  EXPECT_EQ(true, transport_socket->canFlushClose());
  Buffer::OwnedImpl buffer;
  Network::IoResult result = transport_socket->doRead(buffer);
  EXPECT_EQ(Network::PostIoAction::Close, result.action_);
  result = transport_socket->doWrite(buffer, true);
  EXPECT_EQ(Network::PostIoAction::Close, result.action_);
  EXPECT_EQ("TLS error: Secret is not supplied by SDS", transport_socket->failureReason());
}

// Validate that if upstream secrets are not yet downloaded from SDS server, Envoy creates
// NotReadySslSocket object to handle upstream connection.
TEST_P(SslSocketTest, UpstreamNotReadySslSocket) {
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  NiceMock<Init::MockManager> init_manager;
  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(factory_context_.server_context_, localInfo()).WillOnce(ReturnRef(local_info));
  EXPECT_CALL(factory_context_, initManager()).WillRepeatedly(ReturnRef(init_manager));
  EXPECT_CALL(factory_context_.server_context_, mainThreadDispatcher())
      .WillRepeatedly(ReturnRef(dispatcher));

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  auto sds_secret_configs =
      tls_context.mutable_common_tls_context()->mutable_tls_certificate_sds_secret_configs()->Add();
  sds_secret_configs->set_name("abc.com");
  sds_secret_configs->mutable_sds_config();
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);
  EXPECT_TRUE(client_cfg->tlsCertificates().empty());
  EXPECT_FALSE(client_cfg->isReady());

  ContextManagerImpl manager(factory_context_.serverFactoryContext());
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(
      std::move(client_cfg), manager, *factory_context_.store_.rootScope());
  auto transport_socket = client_ssl_socket_factory->createTransportSocket(nullptr, nullptr);
  EXPECT_EQ(EMPTY_STRING, transport_socket->protocol());
  EXPECT_EQ(nullptr, transport_socket->ssl());
  EXPECT_EQ(true, transport_socket->canFlushClose());
  Buffer::OwnedImpl buffer;
  Network::IoResult result = transport_socket->doRead(buffer);
  EXPECT_EQ(Network::PostIoAction::Close, result.action_);
  result = transport_socket->doWrite(buffer, true);
  EXPECT_EQ(Network::PostIoAction::Close, result.action_);
  EXPECT_EQ("TLS error: Secret is not supplied by SDS", transport_socket->failureReason());
}

TEST_P(SslSocketTest, TestTransportSocketCallback) {
  // Make MockTransportSocketCallbacks.
  Network::MockIoHandle io_handle;
  NiceMock<Network::MockTransportSocketCallbacks> callbacks;
  ON_CALL(callbacks, ioHandle()).WillByDefault(ReturnRef(io_handle));

  // Make SslSocket.
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  ON_CALL(factory_context_.server_context_, localInfo()).WillByDefault(ReturnRef(local_info));

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);

  ContextManagerImpl manager(factory_context_.serverFactoryContext());
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(
      std::move(client_cfg), manager, *factory_context_.store_.rootScope());

  Network::TransportSocketPtr transport_socket =
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr);

  SslSocket* ssl_socket = dynamic_cast<SslSocket*>(transport_socket.get());

  // If no transport socket callbacks have been set, this method should return nullptr.
  EXPECT_EQ(ssl_socket->transportSocketCallbacks(), nullptr);

  // Otherwise, it should return a pointer to the set callbacks object.
  ssl_socket->setTransportSocketCallbacks(callbacks);
  EXPECT_EQ(ssl_socket->transportSocketCallbacks(), &callbacks);
}

TEST_P(SslSocketTest, AsyncCertSelectionCallbackWhenNotBlocked) {
  // Make MockTransportSocketCallbacks.
  Network::MockIoHandle io_handle;
  NiceMock<Network::MockTransportSocketCallbacks> callbacks;
  ON_CALL(callbacks, ioHandle()).WillByDefault(ReturnRef(io_handle));
  NiceMock<Network::MockConnection> mock_connection;
  ON_CALL(callbacks, connection()).WillByDefault(ReturnRef(mock_connection));

  // Make SslSocket.
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  ON_CALL(factory_context_.server_context_, localInfo()).WillByDefault(ReturnRef(local_info));

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
  auto client_cfg = *ClientContextConfigImpl::create(tls_context, factory_context_);

  ContextManagerImpl manager(factory_context_.serverFactoryContext());
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(
      std::move(client_cfg), manager, *factory_context_.store_.rootScope());

  Network::TransportSocketPtr transport_socket =
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr);

  SslSocket* ssl_socket = dynamic_cast<SslSocket*>(transport_socket.get());
  ssl_socket->setTransportSocketCallbacks(callbacks);

  // Call onAsynchronousCertificateSelectionComplete() when the handshake is NOT in
  // HandshakeBlockedOnAsyncOperation state. This test prevents a regression where
  // an ENVOY_BUG is thrown.
  ssl_socket->onAsynchronousCertificateSelectionComplete();
}

class SslReadBufferLimitTest : public SslSocketTest {
protected:
  void initialize() {
    TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml_),
                              downstream_tls_context_);
    if (max_send_fragment_.has_value()) {
      downstream_tls_context_.mutable_common_tls_context()->mutable_max_send_fragment()->set_value(
          max_send_fragment_.value());
    }
    auto server_cfg =
        *ServerContextConfigImpl::create(downstream_tls_context_, factory_context_, {}, false);
    manager_ = std::make_unique<ContextManagerImpl>(factory_context_.serverFactoryContext());
    server_ssl_socket_factory_ = *ServerSslSocketFactory::create(std::move(server_cfg), *manager_,
                                                                 *server_stats_store_.rootScope());

    socket_ = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
        Network::Test::getCanonicalLoopbackAddress(version_));
    NiceMock<Network::MockListenerConfig> listener_config;
    Server::ThreadLocalOverloadStateOptRef overload_state;
    listener_ = createListener(socket_, listener_callbacks_, runtime_, listener_config,
                               overload_state, *dispatcher_);

    TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml_), upstream_tls_context_);
    if (max_send_fragment_.has_value()) {
      upstream_tls_context_.mutable_common_tls_context()->mutable_max_send_fragment()->set_value(
          max_send_fragment_.value());
    }
    auto client_cfg = *ClientContextConfigImpl::create(upstream_tls_context_, factory_context_);

    client_ssl_socket_factory_ = *ClientSslSocketFactory::create(std::move(client_cfg), *manager_,
                                                                 *client_stats_store_.rootScope());
    auto transport_socket = client_ssl_socket_factory_->createTransportSocket(nullptr, nullptr);
    client_transport_socket_ = transport_socket.get();
    client_connection_ = dispatcher_->createClientConnection(
        socket_->connectionInfoProvider().localAddress(), source_address_,
        std::move(transport_socket), nullptr, nullptr);
    client_connection_->addConnectionCallbacks(client_callbacks_);
    client_connection_->connect();
    read_filter_ = std::make_shared<Network::MockReadFilter>();
  }

  void readBufferLimitTest(uint32_t read_buffer_limit, uint32_t expected_chunk_size,
                           uint32_t write_size, uint32_t num_writes, bool reserve_write_space) {
    initialize();

    EXPECT_CALL(listener_callbacks_, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
          server_connection_ = dispatcher_->createServerConnection(
              std::move(socket), server_ssl_socket_factory_->createDownstreamTransportSocket(),
              stream_info_);
          server_connection_->setBufferLimits(read_buffer_limit);
          server_connection_->addConnectionCallbacks(server_callbacks_);
          server_connection_->addReadFilter(read_filter_);
          EXPECT_EQ("", server_connection_->nextProtocol());
          EXPECT_EQ(read_buffer_limit, server_connection_->bufferLimit());
        });
    EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

    EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
    dispatcher_->run(Event::Dispatcher::RunType::Block);

    uint32_t filter_seen = 0;

    EXPECT_CALL(*read_filter_, onNewConnection());
    EXPECT_CALL(*read_filter_, onData(_, _))
        .WillRepeatedly([&](Buffer::Instance& data, bool) -> Network::FilterStatus {
          EXPECT_GE(expected_chunk_size, data.length());
          filter_seen += data.length();
          data.drain(data.length());
          if (filter_seen == (write_size * num_writes)) {
            server_connection_->close(Network::ConnectionCloseType::FlushWrite);
          }
          return Network::FilterStatus::StopIteration;
        });

    EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void {
          EXPECT_EQ((write_size * num_writes), filter_seen);
          dispatcher_->exit();
        });

    for (uint32_t i = 0; i < num_writes; i++) {
      Buffer::OwnedImpl data(std::string(write_size, 'a'));

      if (reserve_write_space) {
        data.appendSliceForTest(absl::string_view());
        ASSERT_EQ(0, data.describeSlicesForTest().back().data);
      }

      client_connection_->write(data, false);
    }

    dispatcher_->run(Event::Dispatcher::RunType::Block);

    EXPECT_EQ(0UL, server_stats_store_.counter("ssl.connection_error").value());
    EXPECT_EQ(0UL, client_stats_store_.counter("ssl.connection_error").value());
  }

  void singleWriteTest(uint32_t read_buffer_limit, uint32_t bytes_to_write) {
    MockWatermarkBuffer* client_write_buffer = nullptr;
    MockBufferFactory* factory = new StrictMock<MockBufferFactory>;
    dispatcher_ = api_->allocateDispatcher("test_thread", Buffer::WatermarkFactoryPtr{factory});

    // By default, expect 4 buffers to be created - the client and server read and write buffers.
    EXPECT_CALL(*factory, createBuffer_(_, _, _))
        .Times(4)
        .WillOnce([&](absl::AnyInvocable<void()> below_low, absl::AnyInvocable<void()> above_high,
                      absl::AnyInvocable<void()> above_overflow) -> Buffer::Instance* {
          client_write_buffer = new MockWatermarkBuffer(std::move(below_low), std::move(above_high),
                                                        std::move(above_overflow));
          return client_write_buffer;
        })
        .WillRepeatedly([](absl::AnyInvocable<void()> below_low,
                           absl::AnyInvocable<void()> above_high,
                           absl::AnyInvocable<void()> above_overflow) -> Buffer::Instance* {
          return new Buffer::WatermarkBuffer(std::move(below_low), std::move(above_high),
                                             std::move(above_overflow));
        });

    initialize();

    EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });

    EXPECT_CALL(listener_callbacks_, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
          server_connection_ = dispatcher_->createServerConnection(
              std::move(socket), server_ssl_socket_factory_->createDownstreamTransportSocket(),
              stream_info_);
          server_connection_->setBufferLimits(read_buffer_limit);
          server_connection_->addConnectionCallbacks(server_callbacks_);
          server_connection_->addReadFilter(read_filter_);
          EXPECT_EQ("", server_connection_->nextProtocol());
          EXPECT_EQ(read_buffer_limit, server_connection_->bufferLimit());
        });
    EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

    dispatcher_->run(Event::Dispatcher::RunType::Block);

    EXPECT_CALL(*read_filter_, onNewConnection());
    // The read buffer must be drained as it is delivered. Leaving it full keeps the server read
    // buffer above its high watermark, which read disables the connection permanently: once
    // read_disable_count_ is non-zero onReadReady() returns without calling doRead(), so the
    // close below would never be observed and disconnect() would block forever.
    EXPECT_CALL(*read_filter_, onData(_, _))
        .Times(testing::AnyNumber())
        .WillRepeatedly([&](Buffer::Instance& data, bool) -> Network::FilterStatus {
          data.drain(data.length());
          return Network::FilterStatus::StopIteration;
        });

    std::string data_to_write(bytes_to_write, 'a');
    Buffer::OwnedImpl buffer_to_write(data_to_write);
    std::string data_written;
    EXPECT_CALL(*client_write_buffer, move(_))
        .WillRepeatedly(DoAll(AddBufferToStringWithoutDraining(&data_written),
                              Invoke(client_write_buffer, &MockWatermarkBuffer::baseMove)));
    // Two drains are expected: the first from the SSL write below, and the second from
    // ConnectionImpl::closeSocket() in disconnect(). Only the first may exit the dispatcher.
    // closeSocket() is reached synchronously from close(), so exiting on the second drain arms a
    // loop exit while no loop is running, which then terminates disconnect()'s run before the
    // server connection has observed the close.
    EXPECT_CALL(*client_write_buffer, drain(_))
        .WillOnce([&](uint64_t n) -> void {
          client_write_buffer->baseDrain(n);
          dispatcher_->exit();
        })
        .WillOnce([&](uint64_t n) -> void { client_write_buffer->baseDrain(n); });
    client_connection_->write(buffer_to_write, false);
    dispatcher_->run(Event::Dispatcher::RunType::Block);
    EXPECT_EQ(data_to_write, data_written);

    disconnect();
  }

  void disconnect() {
    // With TLS 1.3, the client completes its handshake first, so the server may complete its
    // handshake while the client disconnects.
    EXPECT_CALL(server_callbacks_, onEvent(Network::ConnectionEvent::Connected))
        .Times(testing::AtMost(1));
    EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::LocalClose));
    EXPECT_CALL(server_callbacks_, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });

    client_connection_->close(Network::ConnectionCloseType::NoFlush);
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  // The length of every TLS record the client sent and received.
  struct TlsRecordLengths {
    std::vector<uint16_t> sent;
    std::vector<uint16_t> received;
  };

  // Connects, sends payload from the client to the server, and returns the length of every TLS
  // record the client sent and received, starting with the first handshake record.
  TlsRecordLengths sendAndRecordTlsRecordLengths(const std::string& payload) {
    initialize();

    TlsRecordLengths record_lengths;
#ifndef ENVOY_SSL_OPENSSL
    SSL* client_ssl = dynamic_cast<SslSocket*>(client_transport_socket_)->rawSslForTest();
    SSL_set_msg_callback(client_ssl, [](int is_write, int, int content_type, const void* buf,
                                        size_t len, SSL*, void* arg) {
      if (content_type != SSL3_RT_HEADER || len != SSL3_RT_HEADER_LENGTH) {
        return;
      }
      const auto* header = static_cast<const uint8_t*>(buf);
      auto* lengths = static_cast<TlsRecordLengths*>(arg);
      (is_write ? lengths->sent : lengths->received).push_back((header[3] << 8) | header[4]);
    });
    SSL_set_msg_callback_arg(client_ssl, &record_lengths);
#endif

    EXPECT_CALL(listener_callbacks_, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
          server_connection_ = dispatcher_->createServerConnection(
              std::move(socket), server_ssl_socket_factory_->createDownstreamTransportSocket(),
              stream_info_);
          server_connection_->addConnectionCallbacks(server_callbacks_);
          server_connection_->addReadFilter(read_filter_);
        });
    EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

    EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::Connected))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
    dispatcher_->run(Event::Dispatcher::RunType::Block);

    std::string received;
    EXPECT_CALL(*read_filter_, onNewConnection());
    EXPECT_CALL(*read_filter_, onData(_, _))
        .WillRepeatedly([&](Buffer::Instance& data, bool) -> Network::FilterStatus {
          received.append(data.toString());
          data.drain(data.length());
          if (received.size() == payload.size()) {
            server_connection_->close(Network::ConnectionCloseType::FlushWrite);
          }
          return Network::FilterStatus::StopIteration;
        });
    EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });

    Buffer::OwnedImpl data(payload);
    client_connection_->write(data, false);
    dispatcher_->run(Event::Dispatcher::RunType::Block);

    EXPECT_EQ(payload, received);
    EXPECT_EQ(0UL, server_stats_store_.counter("ssl.connection_error").value());
    EXPECT_EQ(0UL, client_stats_store_.counter("ssl.connection_error").value());
#ifndef ENVOY_SSL_OPENSSL
    // record_lengths goes out of scope on return, but the client connection does not.
    SSL_set_msg_callback(client_ssl, nullptr);
#endif
    return record_lengths;
  }

  static std::string generatePayload(uint32_t size) {
    std::string payload;
    payload.reserve(size);
    for (uint32_t i = 0; i < size; i++) {
      payload.push_back('a' + i % 26);
    }
    return payload;
  }

  std::optional<uint32_t> max_send_fragment_;
  Stats::TestUtil::TestStore server_stats_store_;
  Stats::TestUtil::TestStore client_stats_store_;
  std::shared_ptr<Network::Test::TcpListenSocketImmediateListen> socket_;
  Network::MockTcpListenerCallbacks listener_callbacks_;
  const std::string server_ctx_yaml_ = R"EOF(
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

  const std::string client_ctx_yaml_ = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
)EOF";

  NiceMock<Runtime::MockLoader> runtime_;
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext downstream_tls_context_;
  std::unique_ptr<ContextManagerImpl> manager_;
  Network::DownstreamTransportSocketFactoryPtr server_ssl_socket_factory_;
  Network::ListenerPtr listener_;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext upstream_tls_context_;
  Envoy::Ssl::ClientContextSharedPtr client_ctx_;
  Network::UpstreamTransportSocketFactoryPtr client_ssl_socket_factory_;
  Network::ClientConnectionPtr client_connection_;
  Network::TransportSocket* client_transport_socket_{};
  Network::ConnectionPtr server_connection_;
  NiceMock<Network::MockConnectionCallbacks> server_callbacks_;
  std::shared_ptr<Network::MockReadFilter> read_filter_;
  StrictMock<Network::MockConnectionCallbacks> client_callbacks_;
  Network::Address::InstanceConstSharedPtr source_address_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, SslReadBufferLimitTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(SslReadBufferLimitTest, NoLimit) {
  readBufferLimitTest(0, 256 * 1024, 256 * 1024, 1, false);
}

TEST_P(SslReadBufferLimitTest, NoLimitReserveSpace) { readBufferLimitTest(0, 512, 512, 1, true); }

TEST_P(SslReadBufferLimitTest, NoLimitSmallWrites) {
  readBufferLimitTest(0, 256 * 1024, 1, 256 * 1024, false);
}

TEST_P(SslReadBufferLimitTest, SomeLimit) {
  readBufferLimitTest(32 * 1024, 32 * 1024, 256 * 1024, 1, false);
}

TEST_P(SslReadBufferLimitTest, WritesSmallerThanBufferLimit) { singleWriteTest(5 * 1024, 1024); }

TEST_P(SslReadBufferLimitTest, WritesLargerThanBufferLimit) { singleWriteTest(1024, 5 * 1024); }

TEST_P(SslReadBufferLimitTest, TestBind) {
  std::string address_string = TestUtility::getIpv4Loopback();
  if (version_ == Network::Address::IpVersion::v4) {
    source_address_ = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv4Instance(address_string, 0, nullptr)};
  } else {
    address_string = "::1";
    source_address_ = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv6Instance(address_string, 0, nullptr)};
  }

  initialize();

  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), server_ssl_socket_factory_->createDownstreamTransportSocket(),
            stream_info_);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->addReadFilter(read_filter_);
        EXPECT_EQ("", server_connection_->nextProtocol());
      });
  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(address_string,
            server_connection_->connectionInfoProvider().remoteAddress()->ip()->addressAsString());

  disconnect();
}

// Regression test for https://github.com/envoyproxy/envoy/issues/6617
TEST_P(SslReadBufferLimitTest, SmallReadsIntoSameSlice) {
  // write_size * num_writes must be large enough to cause buffer reserving fragmentation,
  // but smaller than one reservation so the expected slice to be 1.
  const uint32_t write_size = 1;
  const uint32_t num_writes = 12 * 1024;
  const uint32_t read_buffer_limit = write_size * num_writes;
  const uint32_t expected_chunk_size = write_size * num_writes;

  initialize();

  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), server_ssl_socket_factory_->createDownstreamTransportSocket(),
            stream_info_);
        server_connection_->setBufferLimits(read_buffer_limit);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->addReadFilter(read_filter_);
        EXPECT_EQ("", server_connection_->nextProtocol());
        EXPECT_EQ(read_buffer_limit, server_connection_->bufferLimit());
      });
  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  uint32_t filter_seen = 0;

  EXPECT_CALL(*read_filter_, onNewConnection());
  EXPECT_CALL(*read_filter_, onData(_, _))
      .WillRepeatedly([&](Buffer::Instance& data, bool) -> Network::FilterStatus {
        EXPECT_GE(expected_chunk_size, data.length());
        EXPECT_EQ(1, data.getRawSlices().size());
        filter_seen += data.length();
        data.drain(data.length());
        if (filter_seen == (write_size * num_writes)) {
          server_connection_->close(Network::ConnectionCloseType::FlushWrite);
        }
        return Network::FilterStatus::StopIteration;
      });

  EXPECT_CALL(client_callbacks_, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void {
        EXPECT_EQ((write_size * num_writes), filter_seen);
        dispatcher_->exit();
      });

  for (uint32_t i = 0; i < num_writes; i++) {
    Buffer::OwnedImpl data(std::string(write_size, 'a'));
    client_connection_->write(data, false);
  }

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// A record carries at most max_send_fragment bytes of plaintext plus at most 256 bytes of TLS
// overhead.
constexpr uint32_t MaxTlsRecordOverhead = 256;

// max_send_fragment caps every TLS record both sides send, handshake records included, and the data
// still arrives intact.
BORINGSSL_TEST_P(SslReadBufferLimitTest, MaxSendFragment) {
  constexpr uint32_t max_send_fragment = 512;
  constexpr uint32_t write_size = 3 * 16384;
  max_send_fragment_ = max_send_fragment;

  const TlsRecordLengths record_lengths =
      sendAndRecordTlsRecordLengths(generatePayload(write_size));

  // The client's records include its handshake messages and the data.
  EXPECT_GE(record_lengths.sent.size(), write_size / max_send_fragment);
  for (const uint16_t length : record_lengths.sent) {
    EXPECT_LE(length, max_send_fragment + MaxTlsRecordOverhead);
  }
  // The server's records are its handshake messages, including its certificate.
  EXPECT_FALSE(record_lengths.received.empty());
  for (const uint16_t length : record_lengths.received) {
    EXPECT_LE(length, max_send_fragment + MaxTlsRecordOverhead);
  }
}

// A configured value other than BoringSSL's 512 floor is applied as given: the data fills records
// to max_send_fragment bytes of plaintext and no record exceeds it.
BORINGSSL_TEST_P(SslReadBufferLimitTest, MaxSendFragment8192) {
  constexpr uint32_t max_send_fragment = 8192;
  constexpr uint32_t write_size = 3 * 16384;
  max_send_fragment_ = max_send_fragment;

  const TlsRecordLengths record_lengths =
      sendAndRecordTlsRecordLengths(generatePayload(write_size));

  ASSERT_FALSE(record_lengths.sent.empty());
  const uint16_t largest =
      *std::max_element(record_lengths.sent.begin(), record_lengths.sent.end());
  // A record length includes the TLS overhead, so a full max_send_fragment record exceeds it.
  EXPECT_GT(largest, max_send_fragment);
  EXPECT_LE(largest, max_send_fragment + MaxTlsRecordOverhead);
}

// Without max_send_fragment, the same exchange sends records larger than MaxSendFragment allows, so
// that test would catch the setting not being applied.
BORINGSSL_TEST_P(SslReadBufferLimitTest, NoMaxSendFragmentSendsFullSizeRecords) {
  constexpr uint32_t write_size = 3 * 16384;

  const TlsRecordLengths record_lengths =
      sendAndRecordTlsRecordLengths(generatePayload(write_size));

  ASSERT_FALSE(record_lengths.sent.empty());
  ASSERT_FALSE(record_lengths.received.empty());
  EXPECT_GT(*std::max_element(record_lengths.sent.begin(), record_lengths.sent.end()), 16384);
  EXPECT_GT(*std::max_element(record_lengths.received.begin(), record_lengths.received.end()),
            512 + MaxTlsRecordOverhead);
}

// Test asynchronous signing (ECDHE) using a private key provider.
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderAsyncSignSuccess) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            sync_mode: false
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  const std::string successful_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-RSA-AES128-GCM-SHA256
)EOF";

  TestUtilOptions successful_test_options(successful_client_ctx_yaml, server_ctx_yaml, true,
                                          version_);
  testUtil(successful_test_options.setPrivateKeyMethodExpected(true));
}

// Test asynchronous decryption (RSA).
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderAsyncDecryptSuccess) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: decrypt
            sync_mode: false
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  // RSA key exchange doesn't exist in TLS 1.3.
  const std::string successful_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_maximum_protocol_version: TLSv1_2
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  TestUtilOptions successful_test_options(successful_client_ctx_yaml, server_ctx_yaml, true,
                                          version_);
  testUtil(successful_test_options.setPrivateKeyMethodExpected(true));
}

// Test synchronous signing (ECDHE).
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderSyncSignSuccess) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            sync_mode: true
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  const std::string successful_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-RSA-AES128-GCM-SHA256
)EOF";

  TestUtilOptions successful_test_options(successful_client_ctx_yaml, server_ctx_yaml, true,
                                          version_);
  testUtil(successful_test_options.setPrivateKeyMethodExpected(true));
}

// Test synchronous decryption (RSA).
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderSyncDecryptSuccess) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: decrypt
            sync_mode: true
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  // RSA key exchange doesn't exist in TLS 1.3.
  const std::string successful_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_maximum_protocol_version: TLSv1_2
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  TestUtilOptions successful_test_options(successful_client_ctx_yaml, server_ctx_yaml, true,
                                          version_);
  testUtil(successful_test_options.setPrivateKeyMethodExpected(true));
}

// Test fallback for key provider.
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderFallbackSuccess) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: decrypt
            sync_mode: true
            mode: rsa
            is_available: false
        fallback: true
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  // RSA key exchange doesn't exist in TLS 1.3.
  const std::string successful_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_maximum_protocol_version: TLSv1_2
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  TestUtilOptions successful_test_options(successful_client_ctx_yaml, server_ctx_yaml, true,
                                          version_);
  testUtil(successful_test_options.setPrivateKeyMethodExpected(true));
}

// Test asynchronous signing (ECDHE) failure (invalid signature).
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderAsyncSignFailure) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            sync_mode: false
            crypto_error: true
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  const std::string failing_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-RSA-AES128-GCM-SHA256
)EOF";

  TestUtilOptions failing_test_options(failing_client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(failing_test_options.setPrivateKeyMethodExpected(true).setExpectedServerStats(
      "ssl.connection_error"));
}

// Test synchronous signing (ECDHE) failure (invalid signature).
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderSyncSignFailure) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            sync_mode: true
            crypto_error: true
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  const std::string failing_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-RSA-AES128-GCM-SHA256
)EOF";

  TestUtilOptions failing_test_options(failing_client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(failing_test_options.setPrivateKeyMethodExpected(true).setExpectedServerStats(
      "ssl.connection_error"));
}

// Test the sign operation return with an error.
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderSignFailure) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            method_error: true
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  const std::string failing_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-RSA-AES128-GCM-SHA256
)EOF";

  TestUtilOptions failing_test_options(failing_client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(failing_test_options.setPrivateKeyMethodExpected(true).setExpectedServerStats(
      "ssl.connection_error"));
}

// Test the decrypt operation return with an error.
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderDecryptFailure) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: decrypt
            method_error: true
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  // RSA key exchange doesn't exist in TLS 1.3.
  const std::string failing_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_maximum_protocol_version: TLSv1_2
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  TestUtilOptions failing_test_options(failing_client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(failing_test_options.setPrivateKeyMethodExpected(true).setExpectedServerStats(
      "ssl.connection_error"));
}

// Test the sign operation return with an error in complete.
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderAsyncSignCompleteFailure) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            async_method_error: true
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  const std::string failing_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-RSA-AES128-GCM-SHA256
)EOF";

  TestUtilOptions failing_test_options(failing_client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(failing_test_options.setPrivateKeyMethodExpected(true)
               .setExpectedServerCloseEvent(Network::ConnectionEvent::LocalClose)
               .setExpectedServerStats("ssl.connection_error"));
}

// Test the decrypt operation return with an error in complete.
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderAsyncDecryptCompleteFailure) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: decrypt
            async_method_error: true
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      crl:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.crl"
)EOF";
  // RSA key exchange doesn't exist in TLS 1.3.
  const std::string failing_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      tls_maximum_protocol_version: TLSv1_2
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  TestUtilOptions failing_test_options(failing_client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(failing_test_options.setPrivateKeyMethodExpected(true)
               .setExpectedServerCloseEvent(Network::ConnectionEvent::LocalClose)
               .setExpectedServerStats("ssl.connection_error")
               .setExpectedTransportFailureReasonContains("system library")
               .setNotExpectedClientStats("ssl.connection_error"));
}

// Test having one cert with private key method and another with just
// private key.
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderMultiCertSuccess) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH);

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            sync_mode: false
            mode: rsa
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setPrivateKeyMethodExpected(true));
}

// Test having two certs with private key methods. This will
// synchronously fail because the second certificate is a ECDSA one and
// the RSA method can't handle it.
BORINGSSL_TEST_P(SslSocketTest, RsaPrivateKeyProviderMultiCertFail) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH);

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            sync_mode: false
            mode: rsa
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
            expected_operation: sign
            sync_mode: false
            mode: rsa
)EOF";

  TestUtilOptions failing_test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  EXPECT_THROW_WITH_MESSAGE(testUtil(failing_test_options.setPrivateKeyMethodExpected(true)),
                            EnvoyException, "Private key is not RSA.")
}

// Test ECDSA private key method provider mode.
BORINGSSL_TEST_P(SslSocketTest, EcdsaPrivateKeyProviderSuccess) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH);

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
            expected_operation: sign
            mode: ecdsa
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setPrivateKeyMethodExpected(true));
}

// Test having two certs with different private key method modes. It's expected that the ECDSA
// provider mode is being used. RSA provider mode is set to fail with "async_method_error", but
// that's not happening.
BORINGSSL_TEST_P(SslSocketTest, RsaAndEcdsaPrivateKeyProviderMultiCertSuccess) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH);

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            sync_mode: false
            async_method_error: true
            mode: rsa
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
            expected_operation: sign
            mode: ecdsa
)EOF";
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setPrivateKeyMethodExpected(true));
}

// Test having two certs with different private key method modes. ECDSA provider is set to fail.
BORINGSSL_TEST_P(SslSocketTest, RsaAndEcdsaPrivateKeyProviderMultiCertFail) {
  const std::string client_ctx_yaml = absl::StrCat(R"EOF(
    common_tls_context:
      tls_params:
        tls_minimum_protocol_version: TLSv1_2
        tls_maximum_protocol_version: TLSv1_2
        cipher_suites:
        - ECDHE-ECDSA-AES128-GCM-SHA256
        - ECDHE-RSA-AES128-GCM-SHA256
      validation_context:
        verify_certificate_hash: )EOF",
                                                   TEST_SELFSIGNED_ECDSA_P256_CERT_256_HASH);

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
            expected_operation: sign
            sync_mode: false
            mode: rsa
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_cert.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/selfsigned_ecdsa_p256_key.pem"
            expected_operation: sign
            async_method_error: true
            mode: ecdsa
)EOF";
  TestUtilOptions failing_test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(failing_test_options.setPrivateKeyMethodExpected(true)
               .setExpectedServerCloseEvent(Network::ConnectionEvent::LocalClose)
               .setExpectedServerStats("ssl.connection_error"));
}

// Test private key provider and cert validation can work together.
BORINGSSL_TEST_P(SslSocketTest, PrivateKeyProviderWithCertValidation) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key_provider:
        provider_name: test
        typed_config:
          "@type": type.googleapis.com/google.protobuf.Struct
          value:
            private_key_file: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
            expected_operation: sign
            sync_mode: false
            mode: rsa
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setPrivateKeyMethodExpected(true)
               .setExpectedSha256Digest(TEST_NO_SAN_CERT_256_HASH)
               .setExpectedSha1Digest(TEST_NO_SAN_CERT_1_HASH)
               .setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL));
}

TEST_P(SslSocketTest, TestStaplesOcspResponseSuccess) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der"
  ocsp_staple_policy: lenient_stapling
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);

  std::string ocsp_response_path =
      "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der";
  std::string expected_response =
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(ocsp_response_path));

  testUtil(test_options.enableOcspStapling()
               .setExpectedOcspResponse(expected_response)
               .setExpectedServerStats("ssl.ocsp_staple_responses"));
}

TEST_P(SslSocketTest, TestNoOcspStapleWhenNotEnabledOnClient) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der"
  ocsp_staple_policy: must_staple
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options);
}

TEST_P(SslSocketTest, TestOcspStapleOmittedOnSkipStaplingAndResponseExpired) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/unknown_ocsp_resp.der"
  ocsp_staple_policy: lenient_stapling
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.ocsp_staple_omitted").enableOcspStapling());
}

TEST_P(SslSocketTest, TestConnectionFailsOnStapleRequiredAndOcspExpired) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/unknown_ocsp_resp.der"
  ocsp_staple_policy: must_staple
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("ssl.ocsp_staple_failed").enableOcspStapling());
}

TEST_P(SslSocketTest, TestConnectionSucceedsWhenRejectOnExpiredNoOcspResponse) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
  ocsp_staple_policy: strict_stapling
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedServerStats("ssl.ocsp_staple_omitted").enableOcspStapling());
}

TEST_P(SslSocketTest, TestConnectionFailsWhenRejectOnExpiredAndResponseExpired) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/unknown_ocsp_resp.der"
  ocsp_staple_policy: strict_stapling
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("ssl.ocsp_staple_failed").enableOcspStapling());
}

TEST_P(SslSocketTest, TestConnectionFailsWhenCertIsMustStapleAndResponseExpired) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_ocsp_resp.der"
  ocsp_staple_policy: lenient_stapling
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("ssl.ocsp_staple_failed").enableOcspStapling());
}

TEST_P(SslSocketTest, TestFilterMultipleCertsFilterByOcspPolicyFallbackOnFirst) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/ecdsa_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/ecdsa_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/ecdsa_ocsp_resp.der"
  ocsp_staple_policy: must_staple
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-ECDSA-AES128-GCM-SHA256
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  std::string ocsp_response_path =
      "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der";
  std::string expected_response =
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(ocsp_response_path));
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.enableOcspStapling()
               .setExpectedServerStats("ssl.ocsp_staple_responses")
               .setExpectedOcspResponse(expected_response));
}

TEST_P(SslSocketTest, TestConnectionFailsOnMultipleCertificatesNonePassOcspPolicy) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - TLS_RSA_WITH_AES_128_GCM_SHA256
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_ocsp_resp.der"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/ecdsa_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/ecdsa_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/ecdsa_ocsp_resp.der"
  ocsp_staple_policy: must_staple
  )EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-ECDSA-AES128-GCM-SHA256
      - TLS_RSA_WITH_AES_128_GCM_SHA256
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, false, version_);
  testUtil(test_options.setExpectedServerStats("ssl.ocsp_staple_failed").enableOcspStapling());
}

// Of the certificates that the client supports, the most preferred one that adheres to the OCSP
// policy is selected. The two certificates have the same key, so the first loaded is preferred, but
// its OCSP response has no nextUpdate and so counts as expired; with must-staple it is skipped and
// the second, which has a valid response, is selected and stapled.
TEST_P(SslSocketTest, MultiCertSkipsCertFailingOcspPolicy) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_key_preference", "true"}});
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/revoked_ocsp_resp.der"
    - certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_key.pem"
      ocsp_staple:
        filename: "{{ test_rundir }}/test/common/tls/ocsp/test_data/good_ocsp_resp.der"
  ocsp_staple_policy: must_staple
  )EOF";
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_params:
      cipher_suites:
      - ECDHE-RSA-AES128-GCM-SHA256
)EOF";
  const std::string expected_response = TestEnvironment::readFileToStringForTest(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/ocsp/test_data/"
                                  "good_ocsp_resp.der"));
  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.enableOcspStapling()
               .setExpectedServerStats("ssl.ocsp_staple_responses")
               .setExpectedOcspResponse(expected_response));
}

TEST_P(SslSocketTest, Sni) {
  const std::string client_ctx_yaml = R"EOF(
    sni: "foo.bar.com"
    common_tls_context:
  )EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/unittest_key.pem"
)EOF";

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSni("foo.bar.com"));
}

BORINGSSL_TEST_P(SslSocketTest, AsyncCustomCertValidatorSucceeds) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/no_san_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      custom_validator_config:
        name: "envoy.tls.cert_validator.timed_cert_validator"
  sni: "example.com"
)EOF";

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_chain.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns3_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
      custom_validator_config:
        name: "envoy.tls.cert_validator.timed_cert_validator"
)EOF";
  auto* cert_validator_factory = Registry::FactoryRegistry<CertValidatorFactory>::getFactory(
      "envoy.tls.cert_validator.timed_cert_validator");
  static_cast<TimedCertValidatorFactory*>(cert_validator_factory)->resetForTest();
  static_cast<TimedCertValidatorFactory*>(cert_validator_factory)
      ->setValidationTimeOutMs(std::chrono::milliseconds(0));
  static_cast<TimedCertValidatorFactory*>(cert_validator_factory)
      ->setExpectedHostName("example.com");

  TestUtilOptions test_options(client_ctx_yaml, server_ctx_yaml, true, version_);
  testUtil(test_options.setExpectedSha256Digest(TEST_NO_SAN_CERT_256_HASH)
               .setExpectedSha1Digest(TEST_NO_SAN_CERT_1_HASH)
               .setExpectedSerialNumber(TEST_NO_SAN_CERT_SERIAL));
}

BORINGSSL_TEST_P(SslSocketTest, AsyncCustomCertValidatorFails) {
  const std::string server_ctx_yaml = R"EOF(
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
      custom_validator_config:
        name: "envoy.tls.cert_validator.timed_cert_validator"
)EOF";

  // This should fail, since the certificate has been revoked.
  const std::string revoked_client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
)EOF";
  auto* cert_validator_factory = Registry::FactoryRegistry<CertValidatorFactory>::getFactory(
      "envoy.tls.cert_validator.timed_cert_validator");
  static_cast<TimedCertValidatorFactory*>(cert_validator_factory)->resetForTest();
  static_cast<TimedCertValidatorFactory*>(cert_validator_factory)
      ->setValidationTimeOutMs(std::chrono::milliseconds(0));

  TestUtilOptions revoked_test_options(revoked_client_ctx_yaml, server_ctx_yaml, false, version_);
  revoked_test_options.setExpectedServerCloseEvent(Network::ConnectionEvent::LocalClose);
  testUtilClientCertRejected(revoked_test_options.setExpectedServerStats("ssl.fail_verify_error")
                                 .setExpectedVerifyErrorCode(X509_V_ERR_CERT_REVOKED));
}

void testCertificateCompression(Network::Address::IpVersion version,
                                absl::string_view server_compression,
                                absl::string_view client_compression) {
  envoy::config::listener::v3::Listener listener;
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  auto* server_common_context = server_tls_context.mutable_common_tls_context();
  auto* server_cert = server_common_context->add_tls_certificates();
  server_cert->mutable_certificate_chain()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"));
  server_cert->mutable_private_key()->set_filename(
      TestEnvironment::substitute("{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"));
  if (!server_compression.empty()) {
    TestUtility::loadFromYaml(std::string(server_compression),
                              *server_common_context->mutable_certificate_compression());
  }
  updateFilterChain(server_tls_context, *listener.add_filter_chains());

  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  if (!client_compression.empty()) {
    TestUtility::loadFromYaml(
        std::string(client_compression),
        *client_tls_context.mutable_common_tls_context()->mutable_certificate_compression());
  }
  TestUtilOptionsV2 test_options(listener, client_tls_context, true, version);
  testUtilV2(test_options.setClientTlsVersion(TlsParameters::TLSv1_3));
}

BORINGSSL_TEST_P(SslSocketTest, CertificateCompressionBothAlgorithms) {
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert brotli compression successful"},
                                  {"trace", "Cert brotli decompression successful"}}),
      {
        testCertificateCompression(version_, "{brotli: true, zlib: true}",
                                   "{brotli: true, zlib: true}");
      });
}

TEST_P(SslSocketTest, CertificateCompressionNoSharedAlgorithm) {
  EXPECT_LOG_NOT_CONTAINS("trace", "compression successful", {
    testCertificateCompression(version_, "{brotli: true, zlib: false}",
                               "{brotli: false, zlib: true}");
  });
}

TEST_P(SslSocketTest, CertificateCompressionDefaultBehavior) {
  EXPECT_LOG_NOT_CONTAINS("trace", "compression successful",
                          { testCertificateCompression(version_, "", ""); });
}

BORINGSSL_TEST_P(SslSocketTest, CertificateCompressionRuntimeEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tls_certificate_compression_brotli", "true"}});
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"trace", "Cert brotli compression successful"},
                                  {"trace", "Cert brotli decompression successful"}}),
      { testCertificateCompression(version_, "", ""); });
}

#ifdef ENVOY_SSL_OPENSSL
TEST_P(SslSocketTest, CertificateCompressionIgnoredWithOpenSsl) {
  EXPECT_LOG_NOT_CONTAINS("trace", "compression successful", {
    testCertificateCompression(version_, "{brotli: true, zlib: true}",
                               "{brotli: true, zlib: true}");
  });
}
#endif

#if ENVOY_PLATFORM_ENABLE_SEND_RST
// Verify that when a peer aborts the connection with a TCP RST (via Network::ConnectionCloseType::
// AbortReset), the SslSocket skips the TLS close_notify shutdown and the remote side detects the
// close as RemoteReset rather than a graceful close.
TEST_P(SslSocketTest, TlsConnectionResetDetection) {
  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  ON_CALL(transport_socket_factory_context.server_context_, api()).WillByDefault(ReturnRef(*api_));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      THROW_OR_RETURN_VALUE(ServerContextConfigImpl::create(
                                server_tls_context, transport_socket_factory_context, {}, false),
                            std::unique_ptr<ServerContextConfigImpl>);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory =
      THROW_OR_RETURN_VALUE(ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                           *server_stats_store.rootScope()),
                            std::unique_ptr<ServerSslSocketFactory>);

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  const auto local_address = socket->connectionInfoProvider().localAddress();
  Network::MockTcpListenerCallbacks listener_callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener = createListener(std::move(socket), listener_callbacks, runtime_,
                                                 listener_config, overload_state, *dispatcher_);

  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*api_));
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
  Stats::TestUtil::TestStore client_stats_store;
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());

  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      local_address, Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;

  EXPECT_CALL(listener_callbacks, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& accepted_socket) -> void {
        server_connection = dispatcher_->createServerConnection(
            std::move(accepted_socket),
            server_ssl_socket_factory->createDownstreamTransportSocket(), stream_info);
        server_connection->addConnectionCallbacks(server_connection_callbacks);
      });
  EXPECT_CALL(listener_callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  size_t connect_count = 0;
  auto on_connected = [&]() {
    if (++connect_count == 2) {
      server_connection->close(Network::ConnectionCloseType::AbortReset);
    }
  };

  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce(on_connected);
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));

  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce(on_connected);
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&]() -> void {
        EXPECT_EQ(client_connection->detectedCloseType(),
                  StreamInfo::DetectedCloseType::RemoteReset);
        dispatcher_->exit();
      });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}
#endif

// Verify that when the runtime feature is disabled, connection reset is NOT reported
// even when the peer aborts the connection with AbortReset. The test runs on all platforms;
// without `ENVOY_PLATFORM_ENABLE_SEND_RST` the AbortReset degrades to a graceful close, which
// also does not yield RemoteReset.
TEST_P(SslSocketTest, TlsConnectionResetDetectionDisabledByRuntime) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.ssl_socket_report_connection_reset", "false"}});

  const std::string server_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_dns_key.pem"
    validation_context:
      trusted_ca:
        filename: "{{ test_rundir }}/test/common/tls/test_data/ca_cert.pem"
)EOF";

  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      transport_socket_factory_context;
  ON_CALL(transport_socket_factory_context.server_context_, api()).WillByDefault(ReturnRef(*api_));

  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext server_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(server_ctx_yaml), server_tls_context);
  auto server_cfg =
      THROW_OR_RETURN_VALUE(ServerContextConfigImpl::create(
                                server_tls_context, transport_socket_factory_context, {}, false),
                            std::unique_ptr<ServerContextConfigImpl>);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore server_stats_store;
  auto server_ssl_socket_factory =
      THROW_OR_RETURN_VALUE(ServerSslSocketFactory::create(std::move(server_cfg), manager,
                                                           *server_stats_store.rootScope()),
                            std::unique_ptr<ServerSslSocketFactory>);

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(version_));
  const auto local_address = socket->connectionInfoProvider().localAddress();
  Network::MockTcpListenerCallbacks listener_callbacks;
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  Network::ListenerPtr listener = createListener(std::move(socket), listener_callbacks, runtime_,
                                                 listener_config, overload_state, *dispatcher_);

  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*api_));
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
  Stats::TestUtil::TestStore client_stats_store;
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());

  Network::ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      local_address, Network::Address::InstanceConstSharedPtr(),
      client_ssl_socket_factory->createTransportSocket(nullptr, nullptr), nullptr, nullptr);

  Network::ConnectionPtr server_connection;
  Network::MockConnectionCallbacks server_connection_callbacks;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;

  EXPECT_CALL(listener_callbacks, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& accepted_socket) -> void {
        server_connection = dispatcher_->createServerConnection(
            std::move(accepted_socket),
            server_ssl_socket_factory->createDownstreamTransportSocket(), stream_info);
        server_connection->addConnectionCallbacks(server_connection_callbacks);
      });
  EXPECT_CALL(listener_callbacks, recordConnectionsAcceptedOnSocketEvent(_));

  Network::MockConnectionCallbacks client_connection_callbacks;
  client_connection->addConnectionCallbacks(client_connection_callbacks);
  client_connection->connect();

  size_t connect_count = 0;
  auto on_connected = [&]() {
    if (++connect_count == 2) {
      server_connection->close(Network::ConnectionCloseType::AbortReset);
    }
  };

  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce(on_connected);
  EXPECT_CALL(server_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));

  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce(on_connected);
  EXPECT_CALL(client_connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&]() -> void {
        // With the runtime feature disabled, reset detection should not be reported.
        EXPECT_NE(client_connection->detectedCloseType(),
                  StreamInfo::DetectedCloseType::RemoteReset);
        dispatcher_->exit();
      });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Regression test for issue #45011. When BoringSSL's error queue contains BOTH a TLS
// protocol-level failure (e.g. SSL_R_CERTIFICATE_VERIFY_FAILED) and a trailing
// ECONNRESET pushed by io_handle_bio's SO_ERROR probe, drainErrorQueue must surface the
// TLS protocol error as the root cause and must NOT set detected_io_error_ to
// ConnectionReset. Otherwise the user-visible failure cause (the cert verify error in
// transport_failure_reason) gets overwritten by the symptomatic peer RST.
TEST_P(SslSocketTest, DrainErrorQueuePrefersCertVerifyOverEconnreset) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*api_));
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore client_stats_store;
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());

  auto transport_socket = client_ssl_socket_factory->createTransportSocket(nullptr, nullptr);
  ASSERT_NE(transport_socket, nullptr);
  auto* ssl_socket = dynamic_cast<SslSocket*>(transport_socket.get());
  ASSERT_NE(ssl_socket, nullptr);

  // The fix is gated on the ssl_socket_report_connection_reset runtime feature (defaults to
  // true) so the ECONNRESET branch in drainErrorQueue is exercised at all.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.ssl_socket_report_connection_reset", "true"}});

  // Start from a clean queue to avoid prior-test pollution.
  ERR_clear_error();
  // Seed the queue in the same order io_handle_bio would: the TLS protocol error first
  // (raised by BoringSSL while parsing the server's bad cert), then the trailing
  // ECONNRESET that the SO_ERROR probe pushes when the peer RSTs.
  ERR_put_error(ERR_LIB_SSL, 0, SSL_R_CERTIFICATE_VERIFY_FAILED, __FILE__, __LINE__);
  ERR_put_error(ERR_LIB_SYS, 0, ECONNRESET, __FILE__, __LINE__);

  SslSocketPeer::drainErrorQueue(*ssl_socket);

  // The trailing ECONNRESET must NOT be reported as the detected IO error; otherwise the
  // upstream connection failure path reports a generic "remote connection failure" and the
  // CERTIFICATE_VERIFY_FAILED diagnostic in transport_failure_reason is lost.
  const auto& detected = SslSocketPeer::detectedIoError(*ssl_socket);
  EXPECT_FALSE(detected.has_value())
      << "detected_io_error_ was set to "
      << (detected.has_value() ? static_cast<int>(*detected) : -1)
      << "; expected unset so the TLS cert-verify failure remains the surfaced root cause.";

  // The cert verify failure must still be visible in the failure reason so operators can
  // continue to diagnose TLS issues via transport_failure_reason in access logs.
  EXPECT_THAT(std::string(SslSocketPeer::failureReason(*ssl_socket)),
              ContainsRegex("TLS_error:.*CERTIFICATE_VERIFY_FAILED"));
}

// Broader contract guard: the same suppression must apply to *any* non-ECONNRESET error
// in the queue, not just the cert-verify reasons. Uses SSL_R_NO_SHARED_CIPHER (a TLS
// protocol error unrelated to cert validation) to lock in that the gate is
// "ECONNRESET wins only if it was the sole queued error", not "ECONNRESET loses only
// to cert-verify failures".
TEST_P(SslSocketTest, DrainErrorQueuePrefersOtherTlsErrorOverEconnreset) {
  const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

  testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
      client_factory_context;
  ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*api_));
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
  TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_tls_context);
  auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  ContextManagerImpl manager(server_factory_context);
  Stats::TestUtil::TestStore client_stats_store;
  auto client_ssl_socket_factory = *ClientSslSocketFactory::create(std::move(client_cfg), manager,
                                                                   *client_stats_store.rootScope());

  auto transport_socket = client_ssl_socket_factory->createTransportSocket(nullptr, nullptr);
  ASSERT_NE(transport_socket, nullptr);
  auto* ssl_socket = dynamic_cast<SslSocket*>(transport_socket.get());
  ASSERT_NE(ssl_socket, nullptr);

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.ssl_socket_report_connection_reset", "true"}});

  ERR_clear_error();
  ERR_put_error(ERR_LIB_SSL, 0, SSL_R_NO_SHARED_CIPHER, __FILE__, __LINE__);
  ERR_put_error(ERR_LIB_SYS, 0, ECONNRESET, __FILE__, __LINE__);

  SslSocketPeer::drainErrorQueue(*ssl_socket);

  const auto& detected = SslSocketPeer::detectedIoError(*ssl_socket);
  EXPECT_FALSE(detected.has_value())
      << "detected_io_error_ was set to "
      << (detected.has_value() ? static_cast<int>(*detected) : -1)
      << "; expected unset so the TLS protocol error remains the surfaced root cause.";
  EXPECT_THAT(std::string(SslSocketPeer::failureReason(*ssl_socket)),
              ContainsRegex("TLS_error:.*NO_SHARED_CIPHER"));
}

// A TLS socket that the kernel aborted, such as by SOCK_DESTROY or bpf_sock_destroy(), fails its
// read with ECONNABORTED, and it reports a reset like ECONNRESET.
class SslSocketConnectionAbortedTest : public SslSocketTest {
protected:
  // Queues the system error, after a TLS protocol error and an earlier system error when each is
  // given, and returns the IO error the socket detects.
  std::optional<Api::IoError::IoErrorCode> detectedIoErrorFor(int sys_errno, int ssl_reason = 0,
                                                              int earlier_sys_errno = 0) {
    const std::string client_ctx_yaml = R"EOF(
  common_tls_context:
    tls_certificates:
      certificate_chain:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_cert.pem"
      private_key:
        filename: "{{ test_rundir }}/test/common/tls/test_data/san_uri_key.pem"
)EOF";

    testing::NiceMock<Server::Configuration::MockTransportSocketFactoryContext>
        client_factory_context;
    ON_CALL(client_factory_context.server_context_, api()).WillByDefault(ReturnRef(*api_));
    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext client_tls_context;
    TestUtility::loadFromYaml(TestEnvironment::substitute(client_ctx_yaml), client_tls_context);
    auto client_cfg = *ClientContextConfigImpl::create(client_tls_context, client_factory_context);
    NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
    ContextManagerImpl manager(server_factory_context);
    Stats::TestUtil::TestStore client_stats_store;
    auto client_ssl_socket_factory = *ClientSslSocketFactory::create(
        std::move(client_cfg), manager, *client_stats_store.rootScope());
    auto transport_socket = client_ssl_socket_factory->createTransportSocket(nullptr, nullptr);
    auto* ssl_socket = dynamic_cast<SslSocket*>(transport_socket.get());
    EXPECT_NE(ssl_socket, nullptr);
    if (ssl_socket == nullptr) {
      return std::nullopt;
    }

    ERR_clear_error();
    if (ssl_reason != 0) {
      ERR_put_error(ERR_LIB_SSL, 0, ssl_reason, __FILE__, __LINE__);
    }
    if (earlier_sys_errno != 0) {
      ERR_put_error(ERR_LIB_SYS, 0, earlier_sys_errno, __FILE__, __LINE__);
    }
    ERR_put_error(ERR_LIB_SYS, 0, sys_errno, __FILE__, __LINE__);
    SslSocketPeer::drainErrorQueue(*ssl_socket);
    return SslSocketPeer::detectedIoError(*ssl_socket);
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, SslSocketConnectionAbortedTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(SslSocketConnectionAbortedTest, ReportsConnectionReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.report_connection_aborted_as_reset", "true"},
       {"envoy.reloadable_features.ssl_socket_report_connection_reset", "true"}});
  EXPECT_EQ(Api::IoError::IoErrorCode::ConnectionReset, detectedIoErrorFor(ECONNABORTED));
  EXPECT_EQ(Api::IoError::IoErrorCode::ConnectionReset, detectedIoErrorFor(ECONNRESET));
  EXPECT_EQ(Api::IoError::IoErrorCode::ConnectionReset,
            detectedIoErrorFor(ECONNABORTED, 0, ECONNRESET));
}

// Another system error queued before the abort stays the root cause, as it does for ECONNRESET.
TEST_P(SslSocketConnectionAbortedTest, OtherSystemErrorWins) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.report_connection_aborted_as_reset", "true"},
       {"envoy.reloadable_features.ssl_socket_report_connection_reset", "true"}});
  EXPECT_FALSE(detectedIoErrorFor(ECONNABORTED, 0, EPIPE).has_value());
}

// A TLS protocol error queued before the abort stays the root cause, as it does for ECONNRESET.
TEST_P(SslSocketConnectionAbortedTest, OtherTlsErrorWins) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.report_connection_aborted_as_reset", "true"},
       {"envoy.reloadable_features.ssl_socket_report_connection_reset", "true"}});
  EXPECT_FALSE(detectedIoErrorFor(ECONNABORTED, SSL_R_NO_SHARED_CIPHER).has_value());
}

TEST_P(SslSocketConnectionAbortedTest, NotReportedWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.report_connection_aborted_as_reset", "false"}});
  EXPECT_FALSE(detectedIoErrorFor(ECONNABORTED).has_value());
  EXPECT_FALSE(detectedIoErrorFor(ECONNABORTED, 0, ECONNRESET).has_value());
  EXPECT_EQ(Api::IoError::IoErrorCode::ConnectionReset, detectedIoErrorFor(ECONNRESET));
}

// The TLS socket reports an abort as a reset only while it reports a lone ECONNRESET as one.
TEST_P(SslSocketConnectionAbortedTest, NotReportedWhenTlsResetReportingDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.report_connection_aborted_as_reset", "true"},
       {"envoy.reloadable_features.ssl_socket_report_connection_reset", "false"}});
  EXPECT_FALSE(detectedIoErrorFor(ECONNABORTED).has_value());
}

} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
