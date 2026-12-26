#include <memory>
#include <string>
#include <tuple>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/extension.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/common.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/tls.pb.h"

#include "source/common/tls/context_manager_impl.h"

#include "test/config/utility.h"
#include "test/extensions/dynamic_modules/util.h"
#include "test/integration/http_integration.h"
#include "test/integration/ssl_utility.h"
#include "test/test_common/environment.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace DynamicModules {
namespace {

using TlsProtocol = envoy::extensions::transport_sockets::tls::v3::TlsParameters::TlsProtocol;

// A downstream TLS listener whose cert validator is a test module, by default
// cert_validator_verify_mode, which accepts every certificate and returns the SSL verify mode its
// configuration names. The listener leaves require_client_certificate unset unless a test sets it,
// so the module alone decides whether a client certificate is required. A test that clears
// module_name_ gets the default validator instead.
class DynamicModuleCertValidatorIntegrationTest
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, TlsProtocol>>,
      public HttpIntegrationTest {
public:
  DynamicModuleCertValidatorIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, std::get<0>(GetParam())) {
    Envoy::Extensions::DynamicModules::DynamicModulesTestEnvironment::setModulesSearchPath();
  }

  static std::string paramsToString(
      const testing::TestParamInfo<std::tuple<Network::Address::IpVersion, TlsProtocol>>& params) {
    return fmt::format("{}_TLSv1_{}", TestUtility::ipVersionToString(std::get<0>(params.param)),
                       std::get<1>(params.param) - 1);
  }

  // `module_mode` is the SSL_VERIFY_* flags the module returns, as one digit from 0 to 3. A test
  // sets the listener up with this, and then starts the server with initialize(), which the router
  // helpers of HttpIntegrationTest call themselves.
  void configure(const std::string& module_mode, bool require_client_certificate = false) {
    module_mode_ = module_mode;
    require_client_certificate_ = require_client_certificate;
  }

  void initialize() override {
    // The server TLS config takes ownership of the validator config.
    envoy::config::core::v3::TypedExtensionConfig* validator_config = nullptr;
    if (!module_name_.empty()) {
      validator_config = new envoy::config::core::v3::TypedExtensionConfig();
      TestUtility::loadFromYaml(fmt::format(R"EOF(
name: envoy.tls.cert_validator.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig
  dynamic_module_config:
    name: {}
  validator_name: test
  validator_config:
    "@type": type.googleapis.com/google.protobuf.StringValue
    value: "{}"
)EOF",
                                            module_name_, module_mode_),
                                *validator_config);
    }
    config_helper_.addSslConfig(ConfigHelper::ServerSslOptions()
                                    .setRsaCert(true)
                                    .setTlsV13(true)
                                    .setRsaCertOcspStaple(false)
                                    .setCustomValidatorConfig(validator_config));
    if (require_client_certificate_) {
      config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        auto* transport_socket = bootstrap.mutable_static_resources()
                                     ->mutable_listeners(0)
                                     ->mutable_filter_chains(0)
                                     ->mutable_transport_socket();
        envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
        ASSERT_TRUE(transport_socket->typed_config().UnpackTo(&tls_context));
        tls_context.mutable_require_client_certificate()->set_value(true);
        std::ignore = transport_socket->mutable_typed_config()->PackFrom(tls_context);
      });
    }
    HttpIntegrationTest::initialize();
    context_manager_ = std::make_unique<ContextManagerImpl>(server_factory_context_);
    registerTestServerPorts({"http"});
  }

  void TearDown() override {
    HttpIntegrationTest::cleanupUpstreamAndDownstream();
    codec_client_.reset();
    context_manager_.reset();
  }

  Network::UpstreamTransportSocketFactoryPtr
  makeClientTransportSocketFactory(bool send_client_certificate) {
    Ssl::ClientSslTransportOptions options;
    options.setTlsVersion(std::get<1>(GetParam()));
    options.no_cert_ = !send_client_certificate;
    return Ssl::createClientSslTransportSocketFactory(options, *context_manager_, *api_,
                                                      &server_factory_context_.serverScope());
  }

  // Connections made from the same factory share the client's TLS session cache.
  Network::ClientConnectionPtr
  makeSslClientConnection(Network::UpstreamTransportSocketFactory& client_factory) {
    return dispatcher_->createClientConnection(Ssl::getSslAddress(version_, lookupPort("http")),
                                               Network::Address::InstanceConstSharedPtr(),
                                               client_factory.createTransportSocket({}, nullptr),
                                               nullptr, nullptr);
  }

  Network::ClientConnectionPtr makeSslClientConnection(bool send_client_certificate) {
    return makeSslClientConnection(*makeClientTransportSocketFactory(send_client_certificate));
  }

  // Sends a request on a new connection and closes the connection after the response. A TLS 1.3
  // server sends its session tickets, if any, before the response, so the client has cached them.
  void sendRequestOnNewConnection(Network::UpstreamTransportSocketFactory& client_factory) {
    codec_client_ = makeHttpConnection(makeSslClientConnection(client_factory));
    auto response =
        sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
    EXPECT_TRUE(response->complete());
    codec_client_->close();
  }

  // Expects the server to reject the handshake of a client. A TLS 1.2 client sees the failure
  // during its own handshake, while a TLS 1.3 client finishes its handshake first and then sees the
  // server close the connection.
  void expectHandshakeRejected(bool send_client_certificate) {
    expectHandshakeRejected(makeSslClientConnection(send_client_certificate));
  }

  void expectHandshakeRejected(Network::ClientConnectionPtr conn) {
    if (std::get<1>(GetParam()) ==
        envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2) {
      auto codec = makeRawHttpConnection(std::move(conn), std::nullopt);
      EXPECT_FALSE(codec->connected());
    } else {
      auto codec = makeHttpConnection(std::move(conn));
      ASSERT_TRUE(codec->waitForDisconnect());
      codec->close();
    }
  }

  // The server counts the failure on its own thread, after the client saw the connection fail.
  void waitForNoCertificateFailures(uint64_t count) {
    if (count == 0) {
      EXPECT_EQ(0u, test_server_->counter(listenerStatPrefix("ssl.fail_verify_no_cert"))->value());
      return;
    }
    test_server_->waitForCounter(listenerStatPrefix("ssl.fail_verify_no_cert"), testing::Eq(count));
  }

  // The listener uses the default cert validator when this is empty.
  std::string module_name_{"cert_validator_verify_mode"};
  std::string module_mode_{"3"};
  bool require_client_certificate_{false};
  std::unique_ptr<ContextManagerImpl> context_manager_;
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsClientVersions, DynamicModuleCertValidatorIntegrationTest,
    testing::Combine(
        testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
        testing::Values(envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_2,
                        envoy::extensions::transport_sockets::tls::v3::TlsParameters::TLSv1_3)),
    DynamicModuleCertValidatorIntegrationTest::paramsToString);

// A module that asks for a mandatory client certificate rejects a client with no certificate, even
// though the listener does not set require_client_certificate.
TEST_P(DynamicModuleCertValidatorIntegrationTest, MandatoryModuleModeRejectsNoClientCertificate) {
  configure("3");
  initialize();
  expectHandshakeRejected(false);
  waitForNoCertificateFailures(1);
}

// The module validates the certificate of a client that sends one.
TEST_P(DynamicModuleCertValidatorIntegrationTest, MandatoryModuleModeAcceptsClientCertificate) {
  configure("3");
  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection(true);
  };
  testRouterRequestAndResponseWithBody(1024, 512, false, false, &creator);
  waitForNoCertificateFailures(0);
}

// A module that asks for an optional client certificate accepts a client with no certificate.
TEST_P(DynamicModuleCertValidatorIntegrationTest, OptionalModuleModeAcceptsNoClientCertificate) {
  configure("1");
  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection(false);
  };
  testRouterRequestAndResponseWithBody(1024, 512, false, false, &creator);
  waitForNoCertificateFailures(0);
}

// require_client_certificate makes an optional client certificate mandatory.
TEST_P(DynamicModuleCertValidatorIntegrationTest, OptionalModuleModeWithRequiredClientCertificate) {
  configure("1", true);
  initialize();
  expectHandshakeRejected(false);
  waitForNoCertificateFailures(1);
}

// A module that asks for no verification does not validate client certificates, so Envoy rejects
// every client when the listener requires one, rather than accepting a certificate the module never
// saw.
TEST_P(DynamicModuleCertValidatorIntegrationTest, NoneModuleModeWithRequiredClientCertificate) {
  configure("0", true);
  initialize();
  expectHandshakeRejected(false);
  expectHandshakeRejected(true);
}

// A module that asks for no verification and a listener that does not require a client certificate
// request no client certificate at all, so a client connects whether or not it has one.
TEST_P(DynamicModuleCertValidatorIntegrationTest, NoneModuleModeRequestsNoClientCertificate) {
  configure("0");
  ConnectionCreationFunction creator = [&]() -> Network::ClientConnectionPtr {
    return makeSslClientConnection(true);
  };
  testRouterRequestAndResponseWithBody(1024, 512, false, false, &creator);
}

// A client that reconnects with the same TLS session cache is verified again, so it is rejected
// once the module no longer accepts its certificate. If the validator supported session resumption,
// the client would resume its session and the module would not be asked.
TEST_P(DynamicModuleCertValidatorIntegrationTest, ModuleVerifiesReconnectingClient) {
  module_name_ = "cert_validator_accept_once";
  initialize();
  auto client_factory = makeClientTransportSocketFactory(true);
  sendRequestOnNewConnection(*client_factory);

  expectHandshakeRejected(makeSslClientConnection(*client_factory));
  test_server_->waitForCounter(listenerStatPrefix("ssl.fail_verify_error"), testing::Eq(1));
  EXPECT_EQ(0u, test_server_->counter(listenerStatPrefix("ssl.session_reused"))->value());
}

// The control for ModuleVerifiesReconnectingClient. The same client resumes its session when the
// listener does not use the module, so that test does not pass only because the client caches no
// session.
TEST_P(DynamicModuleCertValidatorIntegrationTest, ReconnectingClientResumesWithoutModule) {
  module_name_ = "";
  initialize();
  auto client_factory = makeClientTransportSocketFactory(true);
  sendRequestOnNewConnection(*client_factory);

  sendRequestOnNewConnection(*client_factory);
  test_server_->waitForCounter(listenerStatPrefix("ssl.session_reused"), testing::Eq(1));
}

} // namespace
} // namespace DynamicModules
} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
