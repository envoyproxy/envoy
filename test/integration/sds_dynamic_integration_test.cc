#include <memory>
#include <string>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/extensions/transport_sockets/quic/v3/quic_transport.pb.h"
#include "envoy/extensions/transport_sockets/quic/v3/quic_transport.pb.validate.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/service/secret/v3/sds.pb.h"

#include "source/common/config/api_version.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/http/utility.h"
#include "source/common/network/connection_impl.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/thread_local_store.h"

#ifdef ENVOY_ENABLE_QUIC
#include "source/common/quic/client_connection_factory_impl.h"
#endif

#include "source/common/ssl/ssl.h"
#include "source/common/tls/context_manager_impl.h"
#include "source/common/tls/server_context_config_impl.h"
#include "source/common/tls/server_ssl_socket.h"
#include "source/common/tls/utility.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/common/tls/test_private_key_method_provider.h"
#include "test/config/integration/certs/clientcert_hash.h"
#include "test/config/integration/certs/server2cert_info.h"
#include "test/config/integration/certs/servercert_info.h"
#include "test/integration/http_integration.h"
#include "test/integration/server.h"
#include "test/integration/ssl_utility.h"
#include "test/test_common/logging.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/registry.h"
#include "test/test_common/resources.h"
#include "test/test_common/test_time_system.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "integration.h"
#include "utility.h"

using testing::Eq;
using testing::Ge;
namespace Envoy {
namespace Ssl {

// Hack to force linking of the service: https://github.com/google/protobuf/issues/4221.
const envoy::service::secret::v3::SdsDummy _sds_dummy;

struct TestParams {
  Network::Address::IpVersion ip_version;
  Grpc::ClientType sds_grpc_type;
  bool test_quic;
};

std::string sdsTestParamsToString(const ::testing::TestParamInfo<TestParams>& p) {
  return fmt::format("{}_{}_{}", TestUtility::ipVersionToString(p.param.ip_version),
                     p.param.sds_grpc_type == Grpc::ClientType::GoogleGrpc ? "GoogleGrpc"
                                                                           : "EnvoyGrpc",
                     p.param.test_quic ? "UsesQuic" : "UsesTcp");
}

std::vector<TestParams> getSdsTestsParams(bool disable_quic = false) {
  std::vector<TestParams> ret;
  for (auto ip_version : TestEnvironment::getIpVersionsForTest()) {
    for (auto sds_grpc_type : TestEnvironment::getsGrpcVersionsForTest()) {
      ret.push_back(TestParams{ip_version, sds_grpc_type, false});
#ifdef ENVOY_ENABLE_QUIC
      if (!disable_quic) {
        ret.push_back(TestParams{ip_version, sds_grpc_type, true});
      }
#else
      UNREFERENCED_PARAMETER(disable_quic);
      ENVOY_LOG_MISC(warn, "Skipping HTTP/3 as support is compiled out");
#endif
    }
  }
  return ret;
}

// Sds integration base class with following support:
// * functions to create sds upstream, and send sds response
// * functions to create secret protobuf.
class SdsDynamicIntegrationBaseTest : public Grpc::BaseGrpcClientIntegrationParamTest,
                                      public HttpIntegrationTest,
                                      public testing::TestWithParam<TestParams> {
public:
  SdsDynamicIntegrationBaseTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam().ip_version),
        test_quic_(GetParam().test_quic) {
    skip_tag_extraction_rule_check_ = false;
  }

  SdsDynamicIntegrationBaseTest(Http::CodecType downstream_protocol,
                                Network::Address::IpVersion version, const std::string& config)
      : HttpIntegrationTest(downstream_protocol, version, config),
        test_quic_(GetParam().test_quic) {
    skip_tag_extraction_rule_check_ = false;
  }

  Network::Address::IpVersion ipVersion() const override { return GetParam().ip_version; }
  Grpc::ClientType clientType() const override { return GetParam().sds_grpc_type; }
  virtual std::unique_ptr<FakeUpstream>& sdsUpstream() { return fake_upstreams_[0]; }
  // Index in fake_upstreams_ vector of the data plane upstream.
  int dataPlaneUpstreamIndex() { return 1; }

protected:
  void createSdsStream(FakeUpstream&) {
    createXdsConnection();

    AssertionResult result2 = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
    RELEASE_ASSERT(result2, result2.message());
    xds_stream_->startGrpcStream();
  }

  void setUpSdsConfig(envoy::extensions::transport_sockets::tls::v3::SdsSecretConfig* secret_config,
                      const std::string& secret_name,
                      const std::string& sds_cluster = "sds_cluster.lyft.com") {
    secret_config->set_name(secret_name);
    auto* config_source = secret_config->mutable_sds_config();
    config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
    auto* api_config_source = config_source->mutable_api_config_source();
    api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
    api_config_source->set_transport_api_version(envoy::config::core::v3::V3);
    auto* grpc_service = api_config_source->add_grpc_services();
    setGrpcService(*grpc_service, sds_cluster, sdsUpstream()->localAddress());
  }

  envoy::extensions::transport_sockets::tls::v3::Secret getServerSecretRsa() {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(server_cert_rsa_);
    auto* tls_certificate = secret.mutable_tls_certificate();
    tls_certificate->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/servercert.pem"));
    tls_certificate->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/serverkey.pem"));
    return secret;
  }

  envoy::extensions::transport_sockets::tls::v3::Secret getCvcSecret() {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(validation_secret_);
    auto* validation_context = secret.mutable_validation_context();
    validation_context->mutable_trusted_ca()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/cacert.pem"));
    validation_context->add_verify_certificate_hash(TEST_CLIENT_CERT_HASH);
    return secret;
  }

  envoy::extensions::transport_sockets::tls::v3::Secret getCvcSecretWithOnlyTrustedCa() {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(validation_secret_);
    auto* validation_context = secret.mutable_validation_context();
    validation_context->mutable_trusted_ca()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/cacert.pem"));
    return secret;
  }

  envoy::extensions::transport_sockets::tls::v3::Secret getClientSecret() {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(client_cert_);
    auto* tls_certificate = secret.mutable_tls_certificate();
    tls_certificate->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/clientcert.pem"));
    tls_certificate->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/clientkey.pem"));
    return secret;
  }

  envoy::extensions::transport_sockets::tls::v3::Secret
  getWrongSecret(const std::string& secret_name) {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(secret_name);
    secret.mutable_tls_certificate();
    return secret;
  }

  void sendSdsResponse(const envoy::extensions::transport_sockets::tls::v3::Secret& secret) {
    envoy::service::discovery::v3::DiscoveryResponse discovery_response;
    discovery_response.set_version_info("1");
    discovery_response.set_type_url(Config::TestTypeUrl::get().Secret);
    std::ignore = discovery_response.add_resources()->PackFrom(secret);

    xds_stream_->sendGrpcMessage(discovery_response);
  }

  void printServerCounters() {
    std::cerr << "all counters" << std::endl;
    for (const auto& c : test_server_->counters()) {
      std::cerr << "counter: " << c->name() << ", value: " << c->value() << std::endl;
    }
  }

  const std::string server_cert_rsa_{"server_cert_rsa"};
  const std::string server2_cert_rsa_{"server2_cert_rsa"};
  const std::string server_cert_ecdsa_{"server_cert_ecdsa"};
  const std::string validation_secret_{"validation_secret"};
  const std::string client_cert_{"client_cert"};
  bool v3_resource_api_{false};
  bool test_quic_;
};

// Downstream SDS integration test: static Listener with ssl cert from SDS
class SdsDynamicDownstreamIntegrationTest : public SdsDynamicIntegrationBaseTest {
public:
  SdsDynamicDownstreamIntegrationTest()
      : SdsDynamicIntegrationBaseTest(
            (GetParam().test_quic ? Http::CodecType::HTTP3 : Http::CodecType::HTTP1),
            GetParam().ip_version, ConfigHelper::httpProxyConfig(GetParam().test_quic)) {}

  void initialize() override {
    ASSERT(test_quic_ ? downstream_protocol_ == Http::CodecType::HTTP3
                      : downstream_protocol_ == Http::CodecType::HTTP1);
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      config_helper_.configDownstreamTransportSocketWithTls(
          bootstrap,
          [this](
              envoy::extensions::transport_sockets::tls::v3::CommonTlsContext& common_tls_context) {
            configToUseSds(common_tls_context);
          });
      // The SNI of the certificates loaded in this test.
      default_request_headers_.setHost("www.lyft.com");
    });

    if (configure_session_ticket_sds_) {
      config_helper_.addRuntimeOverride("envoy.reloadable_features.quic_session_ticket_support",
                                        "true");
      config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        auto* ts = bootstrap.mutable_static_resources()
                       ->mutable_listeners(0)
                       ->mutable_filter_chains(0)
                       ->mutable_transport_socket();
        if (test_quic_) {
          auto quic_config = MessageUtil::anyConvert<
              envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport>(
              *ts->mutable_typed_config());
          configureSdsSecretConfig(quic_config.mutable_downstream_tls_context()
                                       ->mutable_session_ticket_keys_sds_secret_config());
          std::ignore = ts->mutable_typed_config()->PackFrom(quic_config);
        } else {
          auto tls_context = MessageUtil::anyConvert<
              envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext>(
              *ts->mutable_typed_config());
          configureSdsSecretConfig(tls_context.mutable_session_ticket_keys_sds_secret_config());
          std::ignore = ts->mutable_typed_config()->PackFrom(tls_context);
        }
      });
    }

    if (configure_keylog_) {
      config_helper_.addRuntimeOverride("envoy.restart_features.quic_keylog_support", "true");
    }

    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // Add a static SDS cluster as the first cluster in the list.
      // The SDS cluster needs to appear before the cluster that uses it for secrets, so that it
      // gets initialized first.
      bootstrap.mutable_static_resources()->add_clusters()->MergeFrom(
          bootstrap.static_resources().clusters(0));
      auto* sds_cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      sds_cluster->set_name("sds_cluster.lyft.com");
      sds_cluster->mutable_load_assignment()->set_cluster_name("sds_cluster.lyft.com");
      ConfigHelper::setHttp2(*sds_cluster);
    });

    HttpIntegrationTest::initialize();
    client_ssl_ctx_ = createClientSslTransportSocketFactory({}, context_manager_, *api_,
                                                            &server_factory_context_.serverScope());
  }

  void configToUseSds(
      envoy::extensions::transport_sockets::tls::v3::CommonTlsContext& common_tls_context) {
    common_tls_context.add_alpn_protocols(test_quic_ ? Http::Utility::AlpnNames::get().Http3
                                                     : Http::Utility::AlpnNames::get().Http11);

    // Tests can set a context cipher to verify that certificate-level SDS parameters override it.
    if (!context_cipher_suite_.empty()) {
      common_tls_context.mutable_tls_params()->add_cipher_suites(context_cipher_suite_);
    }

    auto* validation_context = common_tls_context.mutable_validation_context();
    validation_context->mutable_trusted_ca()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/cacert.pem"));
    validation_context->add_verify_certificate_hash(TEST_CLIENT_CERT_HASH);

    // Modify the listener TLS certificate to use SDS.
    auto* secret_config_rsa = common_tls_context.add_tls_certificate_sds_secret_configs();
    if (filesystem_sds_path_.empty()) {
      setUpSdsConfig(secret_config_rsa, server_cert_rsa_);
    } else {
      secret_config_rsa->set_name(server_cert_rsa_);
      auto* config_source = secret_config_rsa->mutable_sds_config();
      config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
      auto* path_config_source = config_source->mutable_path_config_source();
      path_config_source->set_path(filesystem_sds_path_);
      path_config_source->mutable_poll_interval()->set_nanos(50'000'000);
    }

    // Add an additional SDS config for an EC cert (the base test has SDS config for an RSA cert).
    // This is done via the filesystem instead of gRPC to simplify the test setup.
    if (dual_cert_ || multi_cert_) {
      auto* secret_config_ecdsa = common_tls_context.add_tls_certificate_sds_secret_configs();

      secret_config_ecdsa->set_name(server_cert_ecdsa_);
      auto* config_source = secret_config_ecdsa->mutable_sds_config();
      constexpr absl::string_view sds_template =
          R"EOF(
---
version_info: "0"
resources:
- "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret
  name: "{}"
  tls_certificate:
    certificate_chain:
      filename: "{}"
    private_key:
      filename: "{}"
)EOF";

      const std::string sds_content = fmt::format(
          sds_template, server_cert_ecdsa_,
          TestEnvironment::runfilesPath("test/config/integration/certs/server_ecdsacert.pem"),
          TestEnvironment::runfilesPath("test/config/integration/certs/server_ecdsakey.pem"));

      auto sds_path =
          TestEnvironment::writeStringToFileForTest("server_cert_ecdsa.sds.yaml", sds_content);
      config_source->mutable_path_config_source()->set_path(sds_path);
      config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
    }

    // Add one more additional SDS config to test multiple(>2) certs.
    // This is done via the filesystem instead of gRPC to simplify the test setup.
    if (multi_cert_) {
      auto* secret_config_rsa_2 = common_tls_context.add_tls_certificate_sds_secret_configs();

      secret_config_rsa_2->set_name(server2_cert_rsa_);
      auto* config_source = secret_config_rsa_2->mutable_sds_config();
      constexpr absl::string_view sds_template =
          R"EOF(
---
version_info: "0"
resources:
- "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret
  name: "{}"
  tls_certificate:
    certificate_chain:
      filename: "{}"
    private_key:
      filename: "{}"
)EOF";

      const std::string sds_content = fmt::format(
          sds_template, server2_cert_rsa_,
          TestEnvironment::runfilesPath("test/config/integration/certs/server2cert.pem"),
          TestEnvironment::runfilesPath("test/config/integration/certs/server2key.pem"));

      auto sds_path =
          TestEnvironment::writeStringToFileForTest("server2_cert_rsa.sds.yaml", sds_content);
      config_source->mutable_path_config_source()->set_path(sds_path);
      config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
    }

    if (configure_keylog_) {
      ConfigHelper::ServerSslOptions options;
      options.setTlsKeyLogFilter(/*local=*/false, /*remote=*/false, /*local_negative=*/false,
                                 /*remote_negative=*/false, keylog_path_, /*multiple_ips=*/false,
                                 version_);
      ConfigHelper::initializeTlsKeyLog(common_tls_context, options);
    }
  }

  void createUpstreams() override {
    // SDS cluster is H2, while the data cluster is H1.
    addFakeUpstream(Http::CodecType::HTTP2);
    addFakeUpstream(Http::CodecType::HTTP1);
    xds_upstream_ = fake_upstreams_.front().get();
  }

  void waitForSdsUpdateStats(size_t times) {
    test_server_->waitForCounter(
        listenerStatPrefix(test_quic_
                               ? "quic_server_transport_socket_factory.context_config_update_by_sds"
                               : "server_ssl_socket_factory.ssl_context_update_by_sds"),
        Ge(times), std::chrono::milliseconds(5000));
  }

  void TearDown() override {
    cleanUpXdsConnection();
    client_ssl_ctx_.reset();
  }

  Network::ClientConnectionPtr makeSslClientConnection() {
    int port = lookupPort("http");
    if (downstream_protocol_ <= Http::CodecType::HTTP2) {
      Network::Address::InstanceConstSharedPtr address = getSslAddress(version_, port);
      return dispatcher_->createClientConnection(
          address, Network::Address::InstanceConstSharedPtr(),
          client_ssl_ctx_->createTransportSocket(nullptr, nullptr), nullptr, nullptr);
    }
    return makeClientConnectionWithOptions(port, nullptr);
  }

  void configureSdsSecretConfig(
      envoy::extensions::transport_sockets::tls::v3::SdsSecretConfig* sds_config) {
    sds_config->set_name(session_ticket_keys_secret_);
    auto* config_source = sds_config->mutable_sds_config();
    config_source->mutable_path_config_source()->set_path(session_ticket_keys_sds_path_);
    config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
  }

  void writeSessionTicketKeysSdsYaml(const std::string& inline_key_bytes) {
    constexpr absl::string_view sds_template =
        R"EOF(
---
version_info: "0"
resources:
- "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret
  name: "{}"
  session_ticket_keys:
    keys:
    - inline_bytes: "{}"
)EOF";
    const std::string sds_content = fmt::format(sds_template, session_ticket_keys_secret_,
                                                absl::Base64Escape(inline_key_bytes));
    TestEnvironment::writeStringToFileForTest("session_ticket_keys.sds.yaml", sds_content, false);
  }

  void writeEmptySessionTicketKeysSdsYaml() {
    constexpr absl::string_view sds_template =
        R"EOF(
---
version_info: "0"
resources:
- "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.Secret
  name: "{}"
  session_ticket_keys:
    keys: []
)EOF";
    const std::string sds_content = fmt::format(sds_template, session_ticket_keys_secret_);
    TestEnvironment::writeStringToFileForTest("session_ticket_keys.sds.yaml", sds_content, false);
  }

  void usePollingSds(const envoy::extensions::transport_sockets::tls::v3::Secret& secret) {
    envoy::service::discovery::v3::DiscoveryResponse discovery_response;
    discovery_response.set_version_info("initial");
    discovery_response.set_type_url(Config::TestTypeUrl::get().Secret);
    std::ignore = discovery_response.add_resources()->PackFrom(secret);
    filesystem_sds_path_ = TestEnvironment::writeStringToFileForTest(
        "server_cert_rsa.sds.yaml", MessageUtil::getYamlStringFromMessage(discovery_response));
  }

protected:
  Network::UpstreamTransportSocketFactoryPtr client_ssl_ctx_;
  bool dual_cert_{false};
  bool multi_cert_{false};
  bool configure_session_ticket_sds_{false};
  const std::string session_ticket_keys_secret_{"session_ticket_keys"};
  const std::string session_ticket_keys_sds_path_{
      TestEnvironment::temporaryPath("session_ticket_keys.sds.yaml")};
  bool configure_keylog_{false};
  const std::string keylog_path_{TestEnvironment::temporaryPath(TestUtility::uniqueFilename())};
  std::string context_cipher_suite_;
  std::string filesystem_sds_path_;
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, SdsDynamicDownstreamIntegrationTest,
                         testing::ValuesIn(getSdsTestsParams()), sdsTestParamsToString);

static void setUpSdsDynamicKeyRotation() {
  const std::string test_certs = TestEnvironment::runfilesPath("test/config/integration/certs");
  const std::string root = TestEnvironment::temporaryPath("root");
  const std::string server_keycert = root + "/server";
  const std::string server_ecdsa_keycert = root + "/server_ecdsa";
  const std::string empty_keycert = root + "/empty_keycert";

  TestEnvironment::removePath(root);
  TestEnvironment::createPath(server_keycert);
  TestEnvironment::createPath(server_ecdsa_keycert);
  TestEnvironment::createPath(empty_keycert);

  auto copy_file = [](const std::string& src, const std::string& dst) {
    TestEnvironment::writeStringToFileForTest(dst, TestEnvironment::readFileToStringForTest(src),
                                              /*fully_qualified_path=*/true);
  };
  copy_file(test_certs + "/servercert.pem", server_keycert + "/servercert.pem");
  copy_file(test_certs + "/serverkey.pem", server_keycert + "/serverkey.pem");
  copy_file(test_certs + "/server_ecdsacert.pem", server_ecdsa_keycert + "/servercert.pem");
  copy_file(test_certs + "/server_ecdsakey.pem", server_ecdsa_keycert + "/serverkey.pem");

  TestEnvironment::createSymlink(server_keycert, root + "/current");
  TestEnvironment::createSymlink(server_ecdsa_keycert, root + "/new");
  TestEnvironment::createSymlink(empty_keycert, root + "/empty");
}

class SdsDynamicKeyRotationIntegrationTest : public SdsDynamicDownstreamIntegrationTest {
protected:
  envoy::extensions::transport_sockets::tls::v3::Secret getCurrentServerSecret() {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(server_cert_rsa_);
    auto* tls_certificate = secret.mutable_tls_certificate();
    tls_certificate->mutable_certificate_chain()->set_filename(
        TestEnvironment::temporaryPath("root/current/servercert.pem"));
    tls_certificate->mutable_private_key()->set_filename(
        TestEnvironment::temporaryPath("root/current/serverkey.pem"));
    auto* watched_directory = tls_certificate->mutable_watched_directory();
    watched_directory->set_path(TestEnvironment::temporaryPath("root"));
    return secret;
  }
};

// We don't care about multiple gRPC types here, Envoy gRPC is fine, the
// interest is on the filesystem.
INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, SdsDynamicKeyRotationIntegrationTest,
                         testing::ValuesIn(getSdsTestsParams()), sdsTestParamsToString);

// Validate that a basic key-cert rotation works via symlink rename.
TEST_P(SdsDynamicKeyRotationIntegrationTest, BasicRotation) {
#ifdef WIN32
  GTEST_SKIP() << "Atomic directory symlink replacement is not supported on Windows.";
#endif
  v3_resource_api_ = true;
  ASSERT_NO_FATAL_FAILURE(setUpSdsDynamicKeyRotation());

  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getCurrentServerSecret());
  };
  initialize();

  // Initial update from filesystem.
  waitForSdsUpdateStats(1);

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  // First request with server{cert,key}.pem.
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
  cleanupUpstreamAndDownstream();
  // Rotate.
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("root/new"),
                              TestEnvironment::temporaryPath("root/current"));
  waitForSdsUpdateStats(2);
  // The rotation is not a SDS attempt, so no change to these stats.
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());

  // First request with server_ecdsa{cert,key}.pem.
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
}

TEST_P(SdsDynamicKeyRotationIntegrationTest, PollingRotation) {
  v3_resource_api_ = true;
  TestEnvironment::createPath(TestEnvironment::temporaryPath("root/current"));
  TestEnvironment::writeStringToFileForTest(
      TestEnvironment::temporaryPath("root/current/servercert.pem"),
      TestEnvironment::readFileToStringForTest(
          TestEnvironment::runfilesPath("test/config/integration/certs/servercert.pem")),
      true);
  TestEnvironment::writeStringToFileForTest(
      TestEnvironment::temporaryPath("root/current/serverkey.pem"),
      TestEnvironment::readFileToStringForTest(
          TestEnvironment::runfilesPath("test/config/integration/certs/serverkey.pem")),
      true);

  // Use polling without a watched-directory fallback for either SDS or its certificate files.
  auto secret = getCurrentServerSecret();
  secret.mutable_tls_certificate()->clear_watched_directory();
  usePollingSds(secret);
  initialize();
  waitForSdsUpdateStats(1);

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
  cleanupUpstreamAndDownstream();

  // Overwrite both files in place so no move event can trigger the rotation.
  TestEnvironment::writeStringToFileForTest(
      TestEnvironment::temporaryPath("root/current/servercert.pem"),
      TestEnvironment::readFileToStringForTest(
          TestEnvironment::runfilesPath("test/config/integration/certs/server_ecdsacert.pem")),
      true, false);
  TestEnvironment::writeStringToFileForTest(
      TestEnvironment::temporaryPath("root/current/serverkey.pem"),
      TestEnvironment::readFileToStringForTest(
          TestEnvironment::runfilesPath("test/config/integration/certs/server_ecdsakey.pem")),
      true, false);
  waitForSdsUpdateStats(2);

  // An ECDSA-only handshake proves the polled certificate and key reached the TLS context.
  client_ssl_ctx_ = createClientSslTransportSocketFactory(
      ClientSslTransportOptions()
          .setTlsVersion(envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2)
          .setCipherSuites({"ECDHE-ECDSA-AES128-GCM-SHA256"}),
      context_manager_, *api_, &server_factory_context_.serverScope());
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
}

// Validate that rotating to a directory with missing certs is handled.
TEST_P(SdsDynamicKeyRotationIntegrationTest, EmptyRotation) {
#ifdef WIN32
  GTEST_SKIP() << "Atomic directory symlink replacement is not supported on Windows.";
#endif
  v3_resource_api_ = true;
  ASSERT_NO_FATAL_FAILURE(setUpSdsDynamicKeyRotation());

  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getCurrentServerSecret());
  };
  initialize();

  // Initial update from filesystem.
  waitForSdsUpdateStats(1);

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  // First request with server{cert,key}.pem.
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
  cleanupUpstreamAndDownstream();

  // Rotate to an empty directory, this should fail.
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("root/empty"),
                              TestEnvironment::temporaryPath("root/current"));
  test_server_->waitForCounter("sds.server_cert_rsa.key_rotation_failed", Eq(1));
  waitForSdsUpdateStats(1);
  // The rotation is not a SDS attempt, so no change to these stats.
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());

  // Requests continue to work with key/cert pair.
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
}

// Validate that key logging keeps working across key-cert rotations, including
// a rotation that races a connection's handshake:
//   - A connection established before a rotation stays usable afterwards (its
//     handshaker pinned the pre-rotation context).
//   - A second rotation is kicked off and the next connection is opened
//     immediately, so its handshake progresses in parallel with the context
//     swap. The handshaker pins whichever context sslCtx() returns at
//     construction time; both the pre- and post-rotation contexts are complete
//     and valid (the swap is atomic under the factory mutex), so the handshake
//     succeeds and key log lines are written no matter how the two interleave.
// The test asserts only on those race-independent outcomes (request succeeds,
// key log grows), so it is deterministic regardless of the interleaving.
TEST_P(SdsDynamicKeyRotationIntegrationTest, KeyLogRotation) {
#ifdef WIN32
  GTEST_SKIP() << "Atomic directory symlink replacement is not supported on Windows.";
#endif
  v3_resource_api_ = true;
  configure_keylog_ = true;
  ASSERT_NO_FATAL_FAILURE(setUpSdsDynamicKeyRotation());

  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getCurrentServerSecret());
  };
  initialize();

  // Initial update from filesystem.
  waitForSdsUpdateStats(1);

  // The first connection handshakes against the initial context and writes
  // key log lines.
  codec_client_ = makeHttpConnection(makeSslClientConnection());
  sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0,
                                dataPlaneUpstreamIndex());
  waitForAccessLogEntries(keylog_path_, /*client_connection=*/nullptr, /*min_entries=*/1);

  // Rotate while the first connection stays open.
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("root/new"),
                              TestEnvironment::temporaryPath("root/current"));
  waitForSdsUpdateStats(2);

  // The pre-rotation connection still serves requests after the swap.
  sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0,
                                dataPlaneUpstreamIndex());
  cleanupUpstreamAndDownstream();

  // No handshake ran since the wait above, so the file holds only the first
  // connection's lines (their number varies with the negotiated TLS version).
  const auto entries_before = static_cast<uint32_t>(
      waitForAccessLogEntries(keylog_path_, /*client_connection=*/nullptr, /*min_entries=*/1)
          .size());

  // Stage a symlink back to the RSA key/cert. After the first rotation
  // root/current points at the ECDSA key/cert, so rotating to the RSA key/cert
  // is a real cert change that triggers another SDS reload rather than a no-op.
  TestEnvironment::createSymlink(TestEnvironment::temporaryPath("root/server"),
                                 TestEnvironment::temporaryPath("root/next"));

  // Trigger the second rotation and immediately open the next connection so its
  // handshake races the context swap. Either order is valid (see the test
  // comment), so assert only that the request succeeds and the key log grows.
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("root/next"),
                              TestEnvironment::temporaryPath("root/current"));
  codec_client_ = makeHttpConnection(makeSslClientConnection());
  sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0,
                                dataPlaneUpstreamIndex());
  waitForAccessLogEntries(keylog_path_, /*client_connection=*/nullptr,
                          /*min_entries=*/entries_before + 1);

  // Confirm the second rotation eventually applied, so the race above really
  // exercised an in-flight context swap.
  waitForSdsUpdateStats(3);
  cleanupUpstreamAndDownstream();
}

// Rotating the server certificate over SDS while a connection holds the previous TLS context keeps
// the previous certificate chain and private key cached until that connection closes. Closing it
// releases the last reference on the connection's worker thread, which erases them from their
// caches there.
TEST_P(SdsDynamicDownstreamIntegrationTest, RotatedCertificateReleasedByLastConnection) {
  if (test_quic_) {
    GTEST_SKIP() << "QUIC connections do not hold the TLS context of a server SSL socket";
  }
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getServerSecretRsa());
  };
  initialize();
  waitForSdsUpdateStats(1);

  // Look the server's caches up on its main thread; their sizes can be read from this thread.
  std::shared_ptr<Extensions::TransportSockets::Tls::CertChainCache> cert_chains;
  std::shared_ptr<Extensions::TransportSockets::Tls::PrivateKeyCache> private_keys;
  absl::Notification looked_up;
  test_server_->server().dispatcher().post([&]() {
    cert_chains = Extensions::TransportSockets::Tls::getCertChainCache(
        test_server_->server().singletonManager());
    private_keys = Extensions::TransportSockets::Tls::getPrivateKeyCache(
        test_server_->server().singletonManager());
    looked_up.Notify();
  });
  looked_up.WaitForNotification();
  const auto wait_for_sizes = [&](size_t expected) {
    for (int i = 0;
         i < 1000 && (cert_chains->size() != expected || private_keys->size() != expected); ++i) {
      timeSystem().advanceTimeWait(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(cert_chains->size(), expected);
    EXPECT_EQ(private_keys->size(), expected);
  };
  wait_for_sizes(1);

  // This connection's TLS socket holds the context built from the first certificate.
  codec_client_ = makeHttpConnection(makeSslClientConnection());
  sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0,
                                dataPlaneUpstreamIndex());

  // Rotate to a different certificate and key. The open connection keeps the previous ones
  // cached alongside the new ones.
  envoy::extensions::transport_sockets::tls::v3::Secret rotated = getServerSecretRsa();
  rotated.mutable_tls_certificate()->mutable_certificate_chain()->set_filename(
      TestEnvironment::runfilesPath("test/config/integration/certs/server2cert.pem"));
  rotated.mutable_tls_certificate()->mutable_private_key()->set_filename(
      TestEnvironment::runfilesPath("test/config/integration/certs/server2key.pem"));
  sendSdsResponse(rotated);
  waitForSdsUpdateStats(2);
  wait_for_sizes(2);

  // Closing the connection releases the previous certificate and key.
  EXPECT_LOG_CONTAINS("debug", "tls: released parsed PEM entry, 1 entries", {
    cleanupUpstreamAndDownstream();
    wait_for_sizes(1);
  });
}

// A test that SDS server send a good server secret for a static listener.
// The first ssl request should be OK.
TEST_P(SdsDynamicDownstreamIntegrationTest, BasicSuccess) {
  // The mode is selected at startup. Exercise both paths using the existing IP-version matrix.
  config_helper_.addRuntimeOverride("envoy.restart_features.enable_stats_explicit_tags",
                                    useExplicitStatsTags() ? "true" : "false");
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getServerSecretRsa());
  };
  initialize();

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  if (clientType() == Grpc::ClientType::GoogleGrpc) {
    auto* store = dynamic_cast<Stats::ThreadLocalStoreImpl*>(&test_server_->statStore());
    ASSERT_NE(nullptr, store);
    EXPECT_EQ(useExplicitStatsTags(), store->useExplicitTags());
    for (const auto* counter :
         {"google_grpc_client_creation", "streams_total", "streams_closed_12"}) {
      expectStatTags(fmt::format("sds.server_cert_rsa.grpc.sds_cluster.lyft.com.{}", counter),
                     fmt::format("sds.grpc.{}", counter),
                     {{"envoy.xds_resource_name", server_cert_rsa_},
                      {"envoy.google_grpc_client_prefix", "sds_cluster.lyft.com"}});
    }
  }

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());
}

// Verify that certificate-level TLS parameters delivered through SDS override the context-level
// parameters and that a subsequent SDS update removes the override.
TEST_P(SdsDynamicDownstreamIntegrationTest, CertificateTlsParams) {
  if (test_quic_) {
    GTEST_SKIP() << "QUIC uses TLS 1.3, which ignores the configured TLS 1.2 cipher suites";
  }

  // Set AES128 at the context level as the value the SDS certificate must override.
  context_cipher_suite_ = "ECDHE-RSA-AES128-GCM-SHA256";
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    auto secret = getServerSecretRsa();
    // Deliver AES256 in the certificate-level TLS parameters through the ordinary SDS stream.
    secret.mutable_tls_certificate()->mutable_tls_params()->add_cipher_suites(
        "ECDHE-RSA-AES256-GCM-SHA384");
    sendSdsResponse(secret);
  };
  initialize();

  // Offer both ciphers so the server's effective certificate-level policy determines the result.
  client_ssl_ctx_ = createClientSslTransportSocketFactory(
      ClientSslTransportOptions{}
          .setTlsVersion(envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2)
          .setCipherSuites({"ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384"}),
      context_manager_, *api_, &server_factory_context_.serverScope());
  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };

  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
  // The SDS certificate's AES256 restriction must override the context's AES128 restriction.
  EXPECT_EQ(1, test_server_->counter(listenerStatPrefix("ssl.ciphers.ECDHE-RSA-AES256-GCM-SHA384"))
                   ->value());
  cleanupUpstreamAndDownstream();

  // Remove certificate-level TLS parameters through SDS, leaving the context baseline in effect.
  sendSdsResponse(getServerSecretRsa());
  waitForSdsUpdateStats(2);

  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
  // Without a certificate override, the context-level AES128 restriction must be restored.
  EXPECT_EQ(1, test_server_->counter(listenerStatPrefix("ssl.ciphers.ECDHE-RSA-AES128-GCM-SHA256"))
                   ->value());
  // The unchanged AES256 count proves that the restored context baseline excludes AES256.
  EXPECT_EQ(1, test_server_->counter(listenerStatPrefix("ssl.ciphers.ECDHE-RSA-AES256-GCM-SHA384"))
                   ->value());
  // Both SDS resources must be accepted: one adding the override and one removing it.
  EXPECT_EQ(2, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());
}

TEST_P(SdsDynamicDownstreamIntegrationTest, DualCert) {
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getServerSecretRsa());
  };

  dual_cert_ = true;
  initialize();

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };

  client_ssl_ctx_ = createClientSslTransportSocketFactory(
      ClientSslTransportOptions()
          .setTlsVersion(envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2)
          .setCipherSuites({"ECDHE-ECDSA-AES128-GCM-SHA256"}),
      context_manager_, *api_, &server_factory_context_.serverScope());
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  cleanupUpstreamAndDownstream();
  client_ssl_ctx_ = createClientSslTransportSocketFactory(
      ClientSslTransportOptions()
          .setTlsVersion(envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2)
          .setCipherSuites({"ECDHE-RSA-AES128-GCM-SHA256"}),
      context_manager_, *api_, &server_factory_context_.serverScope());
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_ecdsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_ecdsa.update_rejected")->value());

  // QUIC ignores the `setTlsVersion` set above and always uses TLS 1.3, and TLS 1.3 ignores the
  // `setCipherSuites`, so in the QUIC config, this test only uses one of the certs.
  if (!test_quic_) {
    EXPECT_EQ(1,
              test_server_->counter(listenerStatPrefix("ssl.ciphers.ECDHE-RSA-AES128-GCM-SHA256"))
                  ->value());
    EXPECT_EQ(1,
              test_server_->counter(listenerStatPrefix("ssl.ciphers.ECDHE-ECDSA-AES128-GCM-SHA256"))
                  ->value());
  }
}

// A test that multiple(>2) sds configs are provided. More than one RSA/ECDSA cert
// is allowed if they has different server name pattern(DNS SAN or subject name),
// different server name patterns will be used to match SNI in cert selection.
// Detailed behaviors of cert selection are tested in SslSocketTest with static
// tls_certificates config. This test is to verify multiple certificates can be loaded
// via sds and give a simple case of selecting cert based on SNI.
TEST_P(SdsDynamicDownstreamIntegrationTest, MultipleCerts) {
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getServerSecretRsa());
  };

  multi_cert_ = true;
  initialize();

  client_ssl_ctx_ = createClientSslTransportSocketFactory(
      ClientSslTransportOptions()
          .setSni("www.lyft.com")
          .setTlsVersion(envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2)
          .setCipherSuites({"ECDHE-RSA-AES128-GCM-SHA256"}),
      context_manager_, *api_, &server_factory_context_.serverScope());
  auto ssl_client1 = makeSslClientConnection();
  codec_client_ = makeRawHttpConnection(std::move(ssl_client1), std::nullopt);
  EXPECT_TRUE(codec_client_->connected());
  codec_client_->connection()->close(Network::ConnectionCloseType::NoFlush);
  // peer certificate is not present when using QUIC
  if (!test_quic_) {
    EXPECT_EQ(TEST_SERVER_CERT_1_HASH,
              codec_client_->connection()->ssl()->sha1PeerCertificateDigest());
    EXPECT_EQ("www.lyft.com", codec_client_->connection()->ssl()->sni());
  }

  cleanupUpstreamAndDownstream();
  client_ssl_ctx_ = createClientSslTransportSocketFactory(
      ClientSslTransportOptions()
          .setSni("www.lyft2.com")
          .setTlsVersion(envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2)
          .setCipherSuites({"ECDHE-RSA-AES128-GCM-SHA256"}),
      context_manager_, *api_, &server_factory_context_.serverScope());
  auto ssl_client2 = makeSslClientConnection();
  codec_client_ = makeRawHttpConnection(std::move(ssl_client2), std::nullopt);
  EXPECT_TRUE(codec_client_->connected());
  codec_client_->connection()->close(Network::ConnectionCloseType::NoFlush);
  // peer certificate is not present when using QUIC
  if (!test_quic_) {
    EXPECT_EQ(TEST_SERVER2_CERT_1_HASH,
              codec_client_->connection()->ssl()->sha1PeerCertificateDigest());
    EXPECT_EQ("www.lyft2.com", codec_client_->connection()->ssl()->sni());
  }

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());
  EXPECT_EQ(1, test_server_->counter("sds.server2_cert_rsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server2_cert_rsa.update_rejected")->value());
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_ecdsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_ecdsa.update_rejected")->value());
}

// A test that SDS server send a bad secret for a static listener,
// The first ssl request should fail at connecting.
// then SDS send a good server secret,  the second request should be OK.
TEST_P(SdsDynamicDownstreamIntegrationTest, WrongSecretFirst) {
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getWrongSecret(server_cert_rsa_));
  };
  initialize();

  codec_client_ = makeRawHttpConnection(makeSslClientConnection(), std::nullopt);
  // the connection state is not connected.
  EXPECT_FALSE(codec_client_->connected());
  codec_client_->connection()->close(Network::ConnectionCloseType::NoFlush);

  // Failure
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());

  sendSdsResponse(getServerSecretRsa());

  // Wait for sds update counter.
  waitForSdsUpdateStats(1);

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());
}

TEST_P(SdsDynamicDownstreamIntegrationTest, SessionTicketKeysViaSds) {
  configure_session_ticket_sds_ = true;
  // Write session ticket keys SDS YAML before server starts.
  writeSessionTicketKeysSdsYaml(std::string(80, '\x01'));
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getServerSecretRsa());
  };
  initialize();

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
}

TEST_P(SdsDynamicDownstreamIntegrationTest, SessionTicketKeysRemovedViaSds) {
  configure_session_ticket_sds_ = true;
  writeSessionTicketKeysSdsYaml(std::string(80, '\x01'));
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getServerSecretRsa());
  };
  initialize();

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
  cleanupUpstreamAndDownstream();

  // Update SDS file to remove session ticket keys.
  writeEmptySessionTicketKeysSdsYaml();
  // Do not wait for SDS update; let the 2nd request race to verify no crash.
  // The connection may resume (old keys still pinned) or do a full handshake
  // (new empty-keys context pinned with resumption disabled). Both are valid.
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());
}

class SdsDynamicDownstreamCertValidationContextTest : public SdsDynamicDownstreamIntegrationTest {
public:
  SdsDynamicDownstreamCertValidationContextTest() = default;

  void initialize() override {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      config_helper_.configDownstreamTransportSocketWithTls(
          bootstrap,
          [this](
              envoy::extensions::transport_sockets::tls::v3::CommonTlsContext& common_tls_context) {
            common_tls_context.add_alpn_protocols(test_quic_
                                                      ? Http::Utility::AlpnNames::get().Http3
                                                      : Http::Utility::AlpnNames::get().Http11);
            configureInlinedCerts(&common_tls_context);
          });

      // Add a static SDS cluster as the first cluster in the list.
      // The SDS cluster needs to appear before the cluster that uses it for secrets, so that it
      // gets initialized first.
      bootstrap.mutable_static_resources()->add_clusters()->MergeFrom(
          bootstrap.static_resources().clusters(0));
      auto* sds_cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      sds_cluster->set_name("sds_cluster.lyft.com");
      sds_cluster->mutable_load_assignment()->set_cluster_name("sds_cluster.lyft.com");
      ConfigHelper::setHttp2(*sds_cluster);

      envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext upstream_tls_context;
      if (share_validation_secret_) {
        // Configure static cluster with SDS config referencing "validation_secret",
        // which is going to be processed before LDS resources.
        ASSERT(use_lds_);
        setUpSdsValidationContext(upstream_tls_context.mutable_common_tls_context());
      }
      // Enable SSL/TLS with a client certificate in the first cluster.
      auto* upstream_tls_certificate =
          upstream_tls_context.mutable_common_tls_context()->add_tls_certificates();
      upstream_tls_certificate->mutable_certificate_chain()->set_filename(
          TestEnvironment::runfilesPath("test/config/integration/certs/clientcert.pem"));
      upstream_tls_certificate->mutable_private_key()->set_filename(
          TestEnvironment::runfilesPath("test/config/integration/certs/clientkey.pem"));
      auto* upstream_transport_socket = bootstrap.mutable_static_resources()
                                            ->mutable_clusters(dataPlaneUpstreamIndex())
                                            ->mutable_transport_socket();
      upstream_transport_socket->set_name("envoy.transport_sockets.tls");
      std::ignore =
          upstream_transport_socket->mutable_typed_config()->PackFrom(upstream_tls_context);
    });

    HttpIntegrationTest::initialize();
    registerTestServerPorts({"http"});
    client_ssl_ctx_ = createClientSslTransportSocketFactory({}, context_manager_, *api_,
                                                            &server_factory_context_.serverScope());
  }

  void configureInlinedCerts(
      envoy::extensions::transport_sockets::tls::v3::CommonTlsContext* common_tls_context) {
    auto* tls_certificate = common_tls_context->add_tls_certificates();
    tls_certificate->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/servercert.pem"));
    tls_certificate->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/serverkey.pem"));
    setUpSdsValidationContext(common_tls_context);
  }

  void setUpSdsValidationContext(
      envoy::extensions::transport_sockets::tls::v3::CommonTlsContext* common_tls_context) {
    if (use_combined_validation_context_) {
      // Modify the listener context validation type to use combined certificate validation
      // context.
      auto* combined_config = common_tls_context->mutable_combined_validation_context();
      auto* default_validation_context = combined_config->mutable_default_validation_context();
      default_validation_context->add_verify_certificate_hash(TEST_CLIENT_CERT_HASH);
      auto* secret_config = combined_config->mutable_validation_context_sds_secret_config();
      setUpSdsConfig(secret_config, validation_secret_);
    } else {
      // Modify the listener context validation type to use dynamic certificate validation
      // context.
      auto* secret_config = common_tls_context->mutable_validation_context_sds_secret_config();
      setUpSdsConfig(secret_config, validation_secret_);
    }
  }

  void createUpstreams() override {
    // SDS cluster for the first cluster.
    addFakeUpstream(Http::CodecType::HTTP2);
    // Fake upstream with SSL/TLS for the second cluster.
    addFakeUpstream(createUpstreamSslContext(), upstreamProtocol(), /*autonomous_upstream=*/false);
    xds_upstream_ = fake_upstreams_.front().get();
  }

  Network::DownstreamTransportSocketFactoryPtr createUpstreamSslContext() {
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    auto* common_tls_context = tls_context.mutable_common_tls_context();
    auto* tls_certificate = common_tls_context->add_tls_certificates();
    tls_certificate->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/clientcert.pem"));
    tls_certificate->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/clientkey.pem"));

    auto cfg = *Extensions::TransportSockets::Tls::ServerContextConfigImpl::create(
        tls_context, factory_context_, {}, false);
    return Extensions::TransportSockets::Tls::ServerSslSocketFactory::create(
               std::move(cfg), context_manager_, upstreamStatsScope())
        .value();
  }

  void TearDown() override {
    cleanUpXdsConnection();

    client_ssl_ctx_.reset();
    cleanupUpstreamAndDownstream();
    codec_client_.reset();
  }

  void enableCombinedValidationContext(bool enable) { use_combined_validation_context_ = enable; }
  void shareValidationSecret(bool share) { share_validation_secret_ = share; }

private:
  bool use_combined_validation_context_{false};
  bool share_validation_secret_{false};
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, SdsDynamicDownstreamCertValidationContextTest,
                         testing::ValuesIn(getSdsTestsParams()), sdsTestParamsToString);

// A test that SDS server send a good certificate validation context for a static listener.
// The first ssl request should be OK.
TEST_P(SdsDynamicDownstreamCertValidationContextTest, BasicSuccess) {
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getCvcSecret());
  };
  initialize();

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.validation_secret.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.validation_secret.update_rejected")->value());
}

// A test that SDS server sends a certificate validation context for a static listener.
// Listener combines default certificate validation context and the dynamic one.
// The first ssl request should be OK.
TEST_P(SdsDynamicDownstreamCertValidationContextTest, CombinedCertValidationContextSuccess) {
  enableCombinedValidationContext(true);
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getCvcSecretWithOnlyTrustedCa());
  };
  initialize();

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.validation_secret.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.validation_secret.update_rejected")->value());
}

// A test that verifies that both: static cluster and LDS listener are updated when using
// the same verification secret (standalone validation context) from the SDS server.
TEST_P(SdsDynamicDownstreamCertValidationContextTest, BasicWithSharedSecret) {
  shareValidationSecret(true);
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getCvcSecret());
  };
  initialize();

  // Wait for "ssl_context_updated_by_sds" counters to indicate that both resources
  // depending on the verification_secret were updated.
  test_server_->waitForCounter(
      "cluster.cluster_0.client_ssl_socket_factory.ssl_context_update_by_sds", Ge(1));
  waitForSdsUpdateStats(1);

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.validation_secret.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.validation_secret.update_rejected")->value());
}

// A test that verifies that both: static cluster and LDS listener are updated when using
// the same verification secret (combined validation context) from the SDS server.
TEST_P(SdsDynamicDownstreamCertValidationContextTest, CombinedValidationContextWithSharedSecret) {
  enableCombinedValidationContext(true);
  shareValidationSecret(true);
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getCvcSecretWithOnlyTrustedCa());
  };
  initialize();

  // Wait for "ssl_context_updated_by_sds" counters to indicate that both resources
  // depending on the verification_secret were updated.
  test_server_->waitForCounter(
      "cluster.cluster_0.client_ssl_socket_factory.ssl_context_update_by_sds", Ge(1));
  waitForSdsUpdateStats(1);

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.validation_secret.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.validation_secret.update_rejected")->value());
}

// Upstream SDS integration test: a static cluster has ssl cert from SDS.
class SdsDynamicUpstreamIntegrationTest : public SdsDynamicIntegrationBaseTest {
public:
  void initialize() override {
    // The SNI of the certificates loaded in this test.
    default_request_headers_.setHost("www.lyft.com");
    if (test_quic_) {
      upstream_tls_ = true;
      setUpstreamProtocol(Http::CodecType::HTTP3);
    }
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // Add a static SDS cluster as the first cluster in the list.
      // The SDS cluster needs to appear before the cluster that uses it for secrets, so that it
      // gets initialized first.
      bootstrap.mutable_static_resources()->add_clusters()->MergeFrom(
          bootstrap.static_resources().clusters(0));
      auto* sds_cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      sds_cluster->set_name("sds_cluster.lyft.com");
      sds_cluster->mutable_load_assignment()->set_cluster_name("sds_cluster.lyft.com");
      ConfigHelper::setHttp2(*sds_cluster);

      // Unwind Quic for SDS cluster.
      if (test_quic_) {
        sds_cluster->clear_transport_socket();
      }

      // change the first cluster with ssl and sds.
      auto* transport_socket = bootstrap.mutable_static_resources()
                                   ->mutable_clusters(dataPlaneUpstreamIndex())
                                   ->mutable_transport_socket();
      envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
      tls_context.set_sni("lyft.com");
      auto* secret_config =
          tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs();
      setUpSdsConfig(secret_config, "client_cert");

      if (test_quic_) {
        envoy::extensions::transport_sockets::quic::v3::QuicUpstreamTransport quic_context;
        quic_context.mutable_upstream_tls_context()->CopyFrom(tls_context);
        transport_socket->set_name("envoy.transport_sockets.quic");
        std::ignore = transport_socket->mutable_typed_config()->PackFrom(quic_context);
      } else {
        transport_socket->set_name("envoy.transport_sockets.tls");
        std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
      }
    });

    HttpIntegrationTest::initialize();
    registerTestServerPorts({"http"});
  }

  void TearDown() override {
    cleanUpXdsConnection();

    cleanupUpstreamAndDownstream();
    codec_client_.reset();

    test_server_.reset();
    fake_upstreams_.clear();
  }

  void createUpstreams() override {
    // SDS cluster for the first cluster.
    addFakeUpstream(Http::CodecType::HTTP2);
    // FakeUpstream with SSL/TLS for the second cluster.
    addFakeUpstream(createUpstreamSslContext(context_manager_, *api_, test_quic_,
                                             &server_factory_context_.serverScope()),
                    upstreamProtocol(), /*autonomous_upstream=*/false);
    xds_upstream_ = fake_upstreams_.front().get();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, SdsDynamicUpstreamIntegrationTest,
                         testing::ValuesIn(getSdsTestsParams()), sdsTestParamsToString);

// To test a static cluster with sds. SDS send a good client secret first.
// The first request should work.
TEST_P(SdsDynamicUpstreamIntegrationTest, BasicSuccess) {
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getClientSecret());
  };

  initialize();

  // There is a race condition here; there are two static clusters:
  // backend cluster_0 with sds and sds_cluster. cluster_0 is created first, its init_manager
  // is called so it issues a sds call, but fail since sds_cluster is not added yet.
  // so cluster_0 is initialized with an empty secret. initialize() will not wait and will return.
  // the testing request will be called, even though in the pre_worker_function, a good sds is
  // send, the cluster will be updated with good secret, the testing request may fail if it is
  // before context is updated. Hence, need to wait for context_update counter.
  test_server_->waitForCounter(
      "cluster.cluster_0.client_ssl_socket_factory.ssl_context_update_by_sds", Ge(1));

  testRouterHeaderOnlyRequestAndResponse(/*create_connection=*/nullptr, dataPlaneUpstreamIndex());

  // Success
  EXPECT_EQ(1, test_server_->counter("sds.client_cert.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.client_cert.update_rejected")->value());
}

// Tests a static cluster with SDS.
// SDS sends a bad client secret first, so the request fails with a 503.
// Then, SDS sends a good client secret, so the second request is successful.
TEST_P(SdsDynamicUpstreamIntegrationTest, WrongSecretFirst) {
  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getWrongSecret(client_cert_));
  };
  initialize();

  // Make a simple request, should get 503
  BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
      lookupPort("http"), "GET", "/test/long/url", "", downstream_protocol_, version_);
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());

  // Wait for the raw TCP connection with bad credentials and close it.
  if (upstreamProtocol() != Http::CodecType::HTTP3) {
    FakeRawConnectionPtr fake_upstream_connection;
    ASSERT_TRUE(
        fake_upstreams_[dataPlaneUpstreamIndex()]->waitForRawConnection(fake_upstream_connection));
    ASSERT_TRUE(fake_upstream_connection->waitForDisconnect());
  }

  test_server_->waitForCounter("sds.client_cert.update_rejected", Ge(1));
  EXPECT_EQ(0, test_server_->counter("sds.client_cert.update_success")->value());

  sendSdsResponse(getClientSecret());
  test_server_->waitForCounter(
      "cluster.cluster_0.client_ssl_socket_factory.ssl_context_update_by_sds", Ge(1));

  test_server_->waitForCounter("sds.client_cert.update_success", Ge(1));
  EXPECT_EQ(1, test_server_->counter("sds.client_cert.update_rejected")->value());

  // Verify the update succeeded.
  testRouterHeaderOnlyRequestAndResponse(/*create_connection=*/nullptr, dataPlaneUpstreamIndex());
}

// Test CDS with SDS. A cluster provided by CDS raises new SDS request for upstream cert.
// TODO(15034) Enable SDS support in QUIC upstream.
class SdsCdsIntegrationTest : public SdsDynamicIntegrationBaseTest {
public:
  void initialize() override {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // The 1st cluster, which already exists in the Bootstrap config, will be the CDS cluster.
      // The 2nd cluster, which will be added, will be the SDS cluster.
      // The 3rd cluster, which will be added after that, will be the dynamic cluster, which will
      // use SDS.
      // The xDS clusters need to appear before the cluster that uses it, so that they get
      // initialized first.

      // The SDS cluster.
      auto* sds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      sds_cluster->MergeFrom(bootstrap.static_resources().clusters(0));
      // The static cluster.
      auto* static_cluster = bootstrap.mutable_static_resources()->add_clusters();
      static_cluster->MergeFrom(bootstrap.static_resources().clusters(0));
      // Make a copy of the static cluster to create and set up the dynamic cluster.
      dynamic_cluster_ = *static_cluster;

      // Set up the first cluster, the CDS cluster.
      auto* cds_cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      cds_cluster->set_name("cds_cluster");
      cds_cluster->mutable_load_assignment()->set_cluster_name("cds_cluster");
      ConfigHelper::setHttp2(*cds_cluster);

      // Set up the second cluster, the SDS cluster.
      sds_cluster->set_name("sds_cluster.lyft.com");
      sds_cluster->mutable_load_assignment()->set_cluster_name("sds_cluster.lyft.com");
      ConfigHelper::setHttp2(*sds_cluster);

      // Set up the dynamic cluster to use SDS.
      dynamic_cluster_.set_name("dynamic");
      dynamic_cluster_.mutable_connect_timeout()->MergeFrom(
          ProtobufUtil::TimeUtil::MillisecondsToDuration(500000));
      auto* transport_socket = dynamic_cluster_.mutable_transport_socket();
      envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
      auto* secret_config =
          tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs();
      setUpSdsConfig(secret_config, "client_cert");

      transport_socket->set_name("envoy.transport_sockets.tls");
      std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);

      // Set up the Bootstrap's CDS config to fetch from the CDS cluster.
      const std::string cds_yaml = R"EOF(
    api_config_source:
      api_type: GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: cds_cluster
      set_node_on_first_message_only: true
)EOF";
      auto* cds = bootstrap.mutable_dynamic_resources()->mutable_cds_config();
      TestUtility::loadFromYaml(cds_yaml, *cds);
    });

    HttpIntegrationTest::initialize();
  }

  void TearDown() override {
    {
      AssertionResult result = sds_connection_->close();
      RELEASE_ASSERT(result, result.message());
      result = sds_connection_->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
      sds_connection_.reset();
    }
    cleanUpXdsConnection();
    cleanupUpstreamAndDownstream();
    codec_client_.reset();
    test_server_.reset();
    fake_upstreams_.clear();
  }

  void createUpstreams() override {
    // CDS Cluster.
    addFakeUpstream(Http::CodecType::HTTP2);
    // SDS Cluster.
    addFakeUpstream(Http::CodecType::HTTP2);
    // Static cluster.
    addFakeUpstream(Http::CodecType::HTTP1);
    xds_upstream_ = fake_upstreams_.front().get();
  }

  std::unique_ptr<FakeUpstream>& cdsUpstream() { return fake_upstreams_[0]; }
  std::unique_ptr<FakeUpstream>& sdsUpstream() override { return fake_upstreams_[1]; }

  void sendCdsResponse() {
    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
    sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(
        Config::TestTypeUrl::get().Cluster, {dynamic_cluster_}, {dynamic_cluster_}, {}, "55");
  }

  void sendSdsResponse2(const envoy::extensions::transport_sockets::tls::v3::Secret& secret,
                        FakeStream& sds_stream) {
    envoy::service::discovery::v3::DiscoveryResponse discovery_response;
    discovery_response.set_version_info("1");
    discovery_response.set_type_url(Config::TestTypeUrl::get().Secret);
    std::ignore = discovery_response.add_resources()->PackFrom(secret);
    sds_stream.sendGrpcMessage(discovery_response);
  }

  envoy::config::cluster::v3::Cluster dynamic_cluster_;
  FakeHttpConnectionPtr sds_connection_;
  FakeStreamPtr sds_stream_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, SdsCdsIntegrationTest, testing::ValuesIn(getSdsTestsParams()),
                         sdsTestParamsToString);

TEST_P(SdsCdsIntegrationTest, BasicSuccess) {
  on_server_init_function_ = [this]() {
    {
      // CDS.
      AssertionResult result = cdsUpstream()->waitForHttpConnection(*dispatcher_, xds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();
      sendCdsResponse();
    }
    {
      // SDS.
      AssertionResult result = sdsUpstream()->waitForHttpConnection(*dispatcher_, sds_connection_);
      RELEASE_ASSERT(result, result.message());

      result = sds_connection_->waitForNewStream(*dispatcher_, sds_stream_);
      RELEASE_ASSERT(result, result.message());
      sds_stream_->startGrpcStream();
      sendSdsResponse2(getClientSecret(), *sds_stream_);
    }
  };
  initialize();

  test_server_->waitForCounter(
      "cluster.dynamic.client_ssl_socket_factory.ssl_context_update_by_sds", Ge(1));
  // The 4 clusters are CDS,SDS,static and dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Ge(4));

  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster, {},
                                                             {}, {}, "42");
  // Successfully removed the dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Eq(3));
}

// A transport socket match factory reused across a CDS update still receives SDS rotations.
TEST_P(SdsCdsIntegrationTest, ReusedMatchFactoryReceivesSecretRotation) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.reuse_unchanged_transport_socket_factories", "true");
  // Only the matches use SDS, so each live match factory counts one update per rotation.
  envoy::config::core::v3::TransportSocket tls_socket;
  auto add_match = [this, &tls_socket](const std::string& name) {
    auto* match = dynamic_cluster_.add_transport_socket_matches();
    match->set_name(name);
    (*match->mutable_match()->mutable_fields())["pod"].set_string_value(name);
    match->mutable_transport_socket()->CopyFrom(tls_socket);
  };
  on_server_init_function_ = [this, &add_match, &tls_socket]() {
    {
      AssertionResult result = cdsUpstream()->waitForHttpConnection(*dispatcher_, xds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();
      tls_socket = dynamic_cluster_.transport_socket();
      dynamic_cluster_.clear_transport_socket();
      add_match("a");
      sendCdsResponse();
    }
    {
      AssertionResult result = sdsUpstream()->waitForHttpConnection(*dispatcher_, sds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = sds_connection_->waitForNewStream(*dispatcher_, sds_stream_);
      RELEASE_ASSERT(result, result.message());
      sds_stream_->startGrpcStream();
      sendSdsResponse2(getClientSecret(), *sds_stream_);
    }
  };
  initialize();
  test_server_->waitForGauge("cluster_manager.active_clusters", Ge(4));

  // Add match "b": "b" is built and "a" is reused.
  add_match("b");
  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(
      Config::TestTypeUrl::get().Cluster, {dynamic_cluster_}, {dynamic_cluster_}, {}, "56");
  test_server_->waitForCounter("cluster.dynamic.transport_socket_match_reused", Eq(1));
  // "a" and "b" each count their initial secret.
  test_server_->waitForCounter(
      "cluster.dynamic.client_ssl_socket_factory.ssl_context_update_by_sds", Ge(2));

  // A rotation reaches both live match factories, including the reused one.
  envoy::extensions::transport_sockets::tls::v3::Secret rotated = getClientSecret();
  rotated.mutable_tls_certificate()->mutable_certificate_chain()->set_filename(
      TestEnvironment::runfilesPath("test/config/integration/certs/server2cert.pem"));
  rotated.mutable_tls_certificate()->mutable_private_key()->set_filename(
      TestEnvironment::runfilesPath("test/config/integration/certs/server2key.pem"));
  envoy::service::discovery::v3::DiscoveryResponse discovery_response;
  discovery_response.set_version_info("2");
  discovery_response.set_type_url(Config::TestTypeUrl::get().Secret);
  std::ignore = discovery_response.add_resources()->PackFrom(rotated);
  sds_stream_->sendGrpcMessage(discovery_response);

  test_server_->waitForCounter("sds.client_cert.update_success", Ge(2));
  test_server_->waitForCounter(
      "cluster.dynamic.client_ssl_socket_factory.ssl_context_update_by_sds", Ge(4));
  // A rebuilt "a" would have counted its initial secret a second time.
  EXPECT_EQ(4, test_server_
                   ->counter("cluster.dynamic.client_ssl_socket_factory.ssl_context_update_by_sds")
                   ->value());
}

// Test SDS cluster with dynamic cluster i.e. declared via CDS.
class SdsDynamicClusterIntegrationTest : public SdsDynamicIntegrationBaseTest {
public:
  void initialize() override {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      // The static cluster.
      auto* static_cluster = bootstrap.mutable_static_resources()->add_clusters();
      static_cluster->MergeFrom(bootstrap.static_resources().clusters(0));
      // Make a copy of the static cluster to create and set up the dynamic cluster.
      dynamic_cluster_ = *static_cluster;

      // Set up the first cluster, the CDS cluster.
      auto* cds_cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      cds_cluster->set_name("cds_cluster");
      cds_cluster->mutable_load_assignment()->set_cluster_name("cds_cluster");
      ConfigHelper::setHttp2(*cds_cluster);

      if (use_bootstrap_eds_) {
        // Add a bootstrap EDS cluster as SDS cluster.
        auto* sds_bootstrap_cluster = bootstrap.mutable_static_resources()->add_clusters();
        sds_bootstrap_cluster->set_type(envoy::config::cluster::v3::Cluster::EDS);
        sds_bootstrap_cluster->set_name("sds_bootstrap_cluster");
        auto* eds_cluster_config = sds_bootstrap_cluster->mutable_eds_cluster_config();
        eds_cluster_config->mutable_eds_config()->set_resource_api_version(
            envoy::config::core::v3::ApiVersion::V3);
        eds_cluster_config->mutable_eds_config()->mutable_path_config_source()->set_path(
            eds_helper_.edsPath());
        envoy::config::endpoint::v3::ClusterLoadAssignment cluster_load_assignment;
        cluster_load_assignment.set_cluster_name("sds_bootstrap_cluster");

        auto* locality_lb_endpoints = cluster_load_assignment.add_endpoints();
        auto* endpoint = locality_lb_endpoints->add_lb_endpoints();
        auto* socket_address =
            endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
        socket_address->set_address(Network::Test::getLoopbackAddressString(version_));
        socket_address->set_port_value(sdsUpstream()->localAddress()->ip()->port());
        eds_helper_.setEds({cluster_load_assignment});
        ConfigHelper::setHttp2(*sds_bootstrap_cluster);
      } else {
        // Make a copy of the static cluster to create and set up the dynamic SDS cluster.
        sds_cluster_ = *static_cluster;

        // Set up the second cluster, the SDS cluster.
        sds_cluster_.set_name(sds_cluster_name_);

        auto* lb_endpoint =
            sds_cluster_.mutable_load_assignment()->mutable_endpoints(0)->mutable_lb_endpoints(0);
        lb_endpoint->mutable_endpoint()
            ->mutable_address()
            ->mutable_socket_address()
            ->set_port_value(sdsUpstream()->localAddress()->ip()->port());
      }
      ConfigHelper::setHttp2(sds_cluster_);

      // Set up the dynamic cluster to use SDS.
      dynamic_cluster_.set_name("dynamic");
      dynamic_cluster_.mutable_connect_timeout()->MergeFrom(
          ProtobufUtil::TimeUtil::MillisecondsToDuration(500000));
      auto* transport_socket = dynamic_cluster_.mutable_transport_socket();
      envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
      auto* secret_config =
          tls_context.mutable_common_tls_context()->add_tls_certificate_sds_secret_configs();
      setUpSdsConfig(secret_config, "client_cert", sds_cluster_name_);
      if (sds_initial_fetch_timeout_.has_value()) {
        secret_config->mutable_sds_config()->mutable_initial_fetch_timeout()->MergeFrom(
            ProtobufUtil::TimeUtil::MillisecondsToDuration(sds_initial_fetch_timeout_->count()));
      }

      transport_socket->set_name("envoy.transport_sockets.tls");
      std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);

      // Set up the Bootstrap's CDS config to fetch from the CDS cluster.
      const std::string cds_yaml = R"EOF(
    api_config_source:
      api_type: GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: cds_cluster
      set_node_on_first_message_only: true
)EOF";
      auto* cds = bootstrap.mutable_dynamic_resources()->mutable_cds_config();
      TestUtility::loadFromYaml(cds_yaml, *cds);
    });

    HttpIntegrationTest::initialize();
  }

  void TearDown() override {
    {
      if (valid_sds_cluster_) {
        AssertionResult result = sds_connection_->close();
        RELEASE_ASSERT(result, result.message());
        result = sds_connection_->waitForDisconnect();
        RELEASE_ASSERT(result, result.message());
        sds_connection_.reset();
      }
    }
    cleanUpXdsConnection();
    cleanupUpstreamAndDownstream();
    codec_client_.reset();
    test_server_.reset();
    fake_upstreams_.clear();
  }

  void createUpstreams() override {
    // CDS Cluster.
    addFakeUpstream(Http::CodecType::HTTP2);
    // SDS Cluster.
    addFakeUpstream(Http::CodecType::HTTP2);
    // Static cluster.
    addFakeUpstream(Http::CodecType::HTTP1);
    xds_upstream_ = fake_upstreams_.front().get();
  }

  std::unique_ptr<FakeUpstream>& cdsUpstream() { return fake_upstreams_[0]; }

  void sendCdsResponse(bool do_not_send_sds_cluster = false) {
    EXPECT_TRUE(compareDiscoveryRequest(Config::TestTypeUrl::get().Cluster, "", {}, {}, {}, true));
    if (!do_not_send_sds_cluster) {
      sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(
          Config::TestTypeUrl::get().Cluster, {sds_cluster_, dynamic_cluster_},
          {sds_cluster_, dynamic_cluster_}, {}, "55");
    } else {
      sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(
          Config::TestTypeUrl::get().Cluster, {dynamic_cluster_}, {dynamic_cluster_}, {}, "55");
    }
  }

  void sendSdsResponse2(const envoy::extensions::transport_sockets::tls::v3::Secret& secret,
                        FakeStream& sds_stream) {
    envoy::service::discovery::v3::DiscoveryResponse discovery_response;
    discovery_response.set_version_info("1");
    discovery_response.set_type_url(Config::TestTypeUrl::get().Secret);
    std::ignore = discovery_response.add_resources()->PackFrom(secret);
    sds_stream.sendGrpcMessage(discovery_response);
  }

  envoy::config::cluster::v3::Cluster dynamic_cluster_;
  envoy::config::cluster::v3::Cluster sds_cluster_;
  bool valid_sds_cluster_{true};
  bool use_bootstrap_eds_{false};
  // Tests where the secret can never be fetched warm the dynamic cluster on this timeout (15s by
  // default) rather than on a secret.
  std::optional<std::chrono::milliseconds> sds_initial_fetch_timeout_;
  std::string sds_cluster_name_;
  FakeHttpConnectionPtr sds_connection_;
  FakeStreamPtr sds_stream_;
  EdsHelper eds_helper_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, SdsDynamicClusterIntegrationTest,
                         testing::ValuesIn(getSdsTestsParams()), sdsTestParamsToString);

// Validate that Envoy accepts dynamic cluster in SDS ApiConfigSource.
TEST_P(SdsDynamicClusterIntegrationTest, BasicSuccess) {
  on_server_init_function_ = [this]() {
    {
      // Send CDS response.
      AssertionResult result = cdsUpstream()->waitForHttpConnection(*dispatcher_, xds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();
      sendCdsResponse();
    }
  };
  sds_cluster_name_ = "sds_dynamic_cluster.lyft.com";
  // The dynamic cluster warms on the secret served below, so initialize() must not wait for the
  // server to finish initializing (it would only return once the SDS initial_fetch_timeout fired).
  defer_listener_finalization_ = true;
  initialize();

  {
    // Send SDS response.
    AssertionResult result = sdsUpstream()->waitForHttpConnection(*dispatcher_, sds_connection_);
    RELEASE_ASSERT(result, result.message());

    result = sds_connection_->waitForNewStream(*dispatcher_, sds_stream_);
    RELEASE_ASSERT(result, result.message());
    sds_stream_->startGrpcStream();
    sendSdsResponse2(getClientSecret(), *sds_stream_);
  }

  // The cluster warms on that secret and the listeners come up: the wait initialize() skipped.
  test_server_->waitUntilListenersReady();

  // Validate that Envoy accepts SDS as dynamic cluster and moves to Live state.
  test_server_->waitForGauge("server.state", Ge(0));
  test_server_->waitForGauge("server.live", Ge(1));

  // Validate that the sds update was successful.
  test_server_->waitForCounter("sds.client_cert.update_success", Ge(1));

  // The 4 clusters are CDS,SDS,static and dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Ge(4));

  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster, {},
                                                             {}, {}, "42");
  // Successfully removed the dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Eq(2));
}

// Validate that Envoy accepts bootstrap EDS cluster in SDS ApiConfigSource.
TEST_P(SdsDynamicClusterIntegrationTest, EdsBootStrapCluster) {
  on_server_init_function_ = [this]() {
    {
      // Send CDS response.
      AssertionResult result = cdsUpstream()->waitForHttpConnection(*dispatcher_, xds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();
      sendCdsResponse(true);
    }
  };
  sds_cluster_name_ = "sds_bootstrap_cluster";
  use_bootstrap_eds_ = true;
  // The dynamic cluster warms on the secret served below, so initialize() must not wait for the
  // server to finish initializing (it would only return once the SDS initial_fetch_timeout fired).
  defer_listener_finalization_ = true;
  initialize();

  {
    // Send SDS response.
    AssertionResult result = sdsUpstream()->waitForHttpConnection(*dispatcher_, sds_connection_);
    RELEASE_ASSERT(result, result.message());

    result = sds_connection_->waitForNewStream(*dispatcher_, sds_stream_);
    RELEASE_ASSERT(result, result.message());
    sds_stream_->startGrpcStream();
    sendSdsResponse2(getClientSecret(), *sds_stream_);
  }

  // The cluster warms on that secret and the listeners come up: the wait initialize() skipped.
  test_server_->waitUntilListenersReady();

  // Validate that Envoy accepts SDS as dynamic cluster and moves to Live state.
  test_server_->waitForGauge("server.state", Ge(0));
  test_server_->waitForGauge("server.live", Ge(1));

  // Validate that the sds update was successful.
  test_server_->waitForCounter("sds.client_cert.update_success", Ge(1));

  // The 4 clusters are CDS,SDS,static and dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Ge(4));

  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster, {},
                                                             {}, {}, "42");
  // Successfully removed the dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Eq(3));
}

// Validate that Envoy starts fine with a non-existent CDS cluster in SDS ApiConfigSource.
TEST_P(SdsDynamicClusterIntegrationTest, ClusterRefersNonExistentSdsCluster) {
  on_server_init_function_ = [this]() {
    {
      // Send CDS Response.
      AssertionResult result = cdsUpstream()->waitForHttpConnection(*dispatcher_, xds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();
      sendCdsResponse(true);
    }
  };
  sds_cluster_name_ = "non_existent_sds_cluster.lyft.com";
  valid_sds_cluster_ = false;
  // The secret can never be fetched: the dynamic cluster warms once the SDS initial fetch times
  // out, which is what lets the server start. Keep that short.
  sds_initial_fetch_timeout_ = std::chrono::milliseconds(100);
  initialize();

  // Validate that Envoy accepts SDS as dynamic cluster and moves to Live state.
  test_server_->waitForGauge("server.state", Ge(0));
  test_server_->waitForGauge("server.live", Ge(1));

  // The secret is never fetched, so the cluster warms on the fetch timeout. With Envoy gRPC the
  // SDS stream goes to the non-existent cluster and fails. Google gRPC has no cluster to look up:
  // it targets the fake upstream directly, which never answers, so there is no stream failure.
  test_server_->waitForCounter("sds.client_cert.init_fetch_timeout", Ge(1));
  if (clientType() == Grpc::ClientType::EnvoyGrpc) {
    // Validate that the secret update failed because SDS cluster is not found.
    test_server_->waitForCounter("sds.client_cert.update_failure", Ge(1));
  }

  // The 3 clusters are CDS, static and dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Ge(3));

  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster, {},
                                                             {}, {}, "42");
  // Successfully removed the dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Eq(2));
}

// Validate that Envoy starts fine with a cyclic dependency between CDS and SDS clusters
// i.e. CDS cluster refers to dynamic SDS cluster and SDS cluster refers to the same CDS cluster.
TEST_P(SdsDynamicClusterIntegrationTest, CdsSdsCyclicDependency) {
  // Google gRPC also uses this name as a stat prefix. Distinguish it from
  // server.dynamic_unknown_fields.
  sds_cluster_name_ = "cyclic_sds_cluster";
  on_server_init_function_ = [this]() {
    {
      // CDS.
      AssertionResult result = cdsUpstream()->waitForHttpConnection(*dispatcher_, xds_connection_);
      RELEASE_ASSERT(result, result.message());
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      RELEASE_ASSERT(result, result.message());
      xds_stream_->startGrpcStream();
      dynamic_cluster_.set_name(sds_cluster_name_);
      sendCdsResponse(true);
    }
  };
  valid_sds_cluster_ = false;
  // The secret can never be fetched: the dynamic cluster warms once the SDS initial fetch times
  // out, which is what lets the server start. Keep that short.
  sds_initial_fetch_timeout_ = std::chrono::milliseconds(100);
  initialize();

  // Validate that Envoy accepts SDS as dynamic cluster and moves to Live state.
  test_server_->waitForGauge("server.state", Ge(0));
  test_server_->waitForGauge("server.live", Ge(1));
  // The secret is never fetched, so the cluster warms on the fetch timeout. With Envoy gRPC the
  // SDS stream goes to the dynamic cluster, which is not up yet, and fails. Google gRPC targets
  // the fake upstream directly, which never answers, so there is no stream failure.
  test_server_->waitForCounter("sds.client_cert.init_fetch_timeout", Ge(1));
  if (clientType() == Grpc::ClientType::EnvoyGrpc) {
    test_server_->waitForCounter("sds.client_cert.update_failure", Ge(1));
  }

  // The 3 clusters are CDS, static and dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Ge(3));

  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster, {},
                                                             {}, {}, "42");
  // Successfully removed the dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Eq(2));
}

// This test verifies that health checks do NOT start before SDS secrets are delivered.
// Regression test of: https://github.com/envoyproxy/envoy/issues/43116
TEST_P(SdsDynamicClusterIntegrationTest, ClusterWarmingWhileHealthCheckBlocksOnSds) {
  defer_listener_finalization_ = true;

  on_server_init_function_ = [this]() {
    AssertionResult result = cdsUpstream()->waitForHttpConnection(*dispatcher_, xds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
    RELEASE_ASSERT(result, result.message());
    xds_stream_->startGrpcStream();

    // Add health check to the dynamic cluster.
    auto* health_check = dynamic_cluster_.add_health_checks();
    health_check->mutable_timeout()->set_seconds(5);
    health_check->mutable_interval()->CopyFrom(ProtobufUtil::TimeUtil::MillisecondsToDuration(100));
    health_check->mutable_no_traffic_interval()->CopyFrom(
        ProtobufUtil::TimeUtil::MillisecondsToDuration(100));
    health_check->mutable_unhealthy_threshold()->set_value(1);
    health_check->mutable_healthy_threshold()->set_value(1);
    health_check->mutable_tcp_health_check();

    // Send CDS response with both SDS cluster and dynamic cluster.
    // The dynamic cluster will start warming, waiting for SDS.
    sendCdsResponse();

    // Wait for SDS connection to be established.
    result = sdsUpstream()->waitForHttpConnection(*dispatcher_, sds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = sds_connection_->waitForNewStream(*dispatcher_, sds_stream_);
    RELEASE_ASSERT(result, result.message());
    sds_stream_->startGrpcStream();

    // Do NOT send SDS response yet - cluster should remain warming.
  };
  sds_cluster_name_ = "sds_dynamic_cluster.lyft.com";

  // The defer_listener_finalization_ = true above ensures that initialize() does not block
  // even though the dynamic cluster is warming while waiting for SDS.
  initialize();

  // Wait for the dynamic cluster to exist and be in warming state.
  test_server_->waitForGauge("cluster.dynamic.warming_state", Eq(1));

  // Health checks must NOT have started while cluster is warming.
  // Note: The counter may exist but its value should be 0.
  auto counter = test_server_->counter("cluster.dynamic.health_check.attempt");
  uint64_t attempt_count = counter ? counter->value() : 0;
  EXPECT_EQ(0, attempt_count) << "Health checks started before SDS secrets were delivered!";

  // Now send the SDS response with actual client certificate.
  sendSdsResponse2(getClientSecret(), *sds_stream_);

  // After SDS secrets are delivered, health checks should start.
  test_server_->waitForCounter("cluster.dynamic.health_check.attempt", Ge(1));

  // Clean up.
  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster, {},
                                                             {}, {}, "42");
  test_server_->waitForGauge("cluster_manager.active_clusters", Eq(2));
}

class SdsDynamicDownstreamPrivateKeyIntegrationTest : public SdsDynamicDownstreamIntegrationTest {
public:
  envoy::extensions::transport_sockets::tls::v3::Secret getCurrentServerPrivateKeyProviderSecret() {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;

    const std::string yaml =
        R"EOF(
name: "abc.com"
tls_certificate:
  certificate_chain:
    filename: "{{ test_tmpdir }}/root/current/servercert.pem"
  private_key_provider:
    provider_name: test
    typed_config:
      "@type": "type.googleapis.com/google.protobuf.Struct"
      value:
        private_key_file: "{{ test_tmpdir }}/root/current/serverkey.pem"
        expected_operation: "sign"
        sync_mode: true
        mode: "rsa"
)EOF";

    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), secret);
    secret.set_name(server_cert_rsa_);

    return secret;
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, SdsDynamicDownstreamPrivateKeyIntegrationTest,
                         testing::ValuesIn(getSdsTestsParams(true)), sdsTestParamsToString);

// Validate that a basic SDS updates work with a private key provider.
BORINGSSL_TEST_P(SdsDynamicDownstreamPrivateKeyIntegrationTest, BasicPrivateKeyProvider) {
  v3_resource_api_ = true;

  ASSERT_NO_FATAL_FAILURE(setUpSdsDynamicKeyRotation());

  // Set up the private key provider.
  Extensions::PrivateKeyMethodProvider::TestPrivateKeyMethodFactory test_factory;
  Registry::InjectFactory<Ssl::PrivateKeyMethodProviderInstanceFactory>
      test_private_key_method_factory(test_factory);

  on_server_init_function_ = [this]() {
    createSdsStream(*sdsUpstream());
    sendSdsResponse(getCurrentServerPrivateKeyProviderSecret());
  };
  initialize();

  EXPECT_EQ(1, test_server_->counter("sds.server_cert_rsa.update_success")->value());
  EXPECT_EQ(0, test_server_->counter("sds.server_cert_rsa.update_rejected")->value());

  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection();
  };
  testRouterHeaderOnlyRequestAndResponse(&creator, dataPlaneUpstreamIndex());

  cleanupUpstreamAndDownstream();
}

class SdsCdsPrivateKeyIntegrationTest : public SdsCdsIntegrationTest {
public:
  envoy::extensions::transport_sockets::tls::v3::Secret getCurrentServerPrivateKeyProviderSecret() {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    const std::string yaml =
        R"EOF(
name: "abc.com"
tls_certificate:
  certificate_chain:
    filename: "{{ test_tmpdir }}/root/current/servercert.pem"
  private_key_provider:
    provider_name: test
    typed_config:
      "@type": "type.googleapis.com/google.protobuf.Struct"
      value:
        private_key_file: "{{ test_tmpdir }}/root/current/serverkey.pem"
        expected_operation: "sign"
        sync_mode: true
        mode: "rsa"
)EOF";

    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), secret);
    secret.set_name(client_cert_);

    return secret;
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, SdsCdsPrivateKeyIntegrationTest,
                         testing::ValuesIn(getSdsTestsParams(true)), sdsTestParamsToString);

// Test private key providers in SDS+CDS setup.
BORINGSSL_TEST_P(SdsCdsPrivateKeyIntegrationTest, BasicSdsCdsPrivateKeyProvider) {
  v3_resource_api_ = true;

  ASSERT_NO_FATAL_FAILURE(setUpSdsDynamicKeyRotation());

  // Set up the private key provider.
  Extensions::PrivateKeyMethodProvider::TestPrivateKeyMethodFactory test_factory;
  Registry::InjectFactory<Ssl::PrivateKeyMethodProviderInstanceFactory>
      test_private_key_method_factory(test_factory);

  on_server_init_function_ = [this]() {
    {
      // CDS.
      AssertionResult result = cdsUpstream()->waitForHttpConnection(*dispatcher_, xds_connection_);
      EXPECT_TRUE(result);
      result = xds_connection_->waitForNewStream(*dispatcher_, xds_stream_);
      EXPECT_TRUE(result);
      xds_stream_->startGrpcStream();
      sendCdsResponse();
    }
    {
      // SDS.
      AssertionResult result = sdsUpstream()->waitForHttpConnection(*dispatcher_, sds_connection_);
      EXPECT_TRUE(result);

      result = sds_connection_->waitForNewStream(*dispatcher_, sds_stream_);
      EXPECT_TRUE(result);
      sds_stream_->startGrpcStream();
      sendSdsResponse2(getCurrentServerPrivateKeyProviderSecret(), *sds_stream_);
    }
  };
  initialize();

  test_server_->waitForCounter(
      "cluster.dynamic.client_ssl_socket_factory.ssl_context_update_by_sds", Ge(1));
  // The 4 clusters are CDS,SDS,static and dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Ge(4));

  sendDiscoveryResponse<envoy::config::cluster::v3::Cluster>(Config::TestTypeUrl::get().Cluster, {},
                                                             {}, {}, "42");
  // Successfully removed the dynamic cluster.
  test_server_->waitForGauge("cluster_manager.active_clusters", Eq(3));
}

} // namespace Ssl
} // namespace Envoy
