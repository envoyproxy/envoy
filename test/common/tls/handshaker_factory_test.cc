#include <openssl/ssl3.h>

#include "envoy/extensions/transport_sockets/tls/v3/tls.pb.h"
#include "envoy/network/transport_socket.h"
#include "envoy/ssl/handshaker.h"

#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/tls/client_ssl_socket.h"
#include "source/common/tls/context_manager_impl.h"
#include "source/common/tls/server_context_config_impl.h"
#include "source/common/tls/server_context_impl.h"
#include "source/common/tls/ssl_handshaker.h"
#include "source/server/process_context_impl.h"

#include "test/common/tls/ssl_test_utility.h"
#include "test/mocks/network/connection.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/environment.h"
#include "test/test_common/registry.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "openssl/evp.h"
#include "openssl/hmac.h"
#include "openssl/ssl.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace {

using ::testing::MockFunction;
using ::testing::Ref;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::WithArg;

// Test-only custom process object which accepts an `SslCtxCb` for in-test SSL_CTX
// manipulation.
class CustomProcessObjectForTest : public ProcessObject {
public:
  CustomProcessObjectForTest(Ssl::SslCtxCb cb) : cb_(cb) {}

  Ssl::SslCtxCb getSslCtxCb() { return cb_; }

  static CustomProcessObjectForTest* get(const ProcessContextOptRef& process_context_opt_ref) {
    auto& process_context = process_context_opt_ref.value().get();
    auto& process_object = dynamic_cast<CustomProcessObjectForTest&>(process_context.get());
    return &process_object;
  }

private:
  Ssl::SslCtxCb cb_;
};

// Example SslHandshakerFactoryImpl demonstrating special-case behavior; in this
// case, using a process context to modify the SSL_CTX.
class HandshakerFactoryImplForTest
    : public Extensions::TransportSockets::Tls::HandshakerFactoryImpl {
public:
  using CreateHandshakerHook =
      std::function<void(const Protobuf::Message&, Ssl::HandshakerFactoryContext&,
                         ProtobufMessage::ValidationVisitor&)>;

  static constexpr char kFactoryName[] = "envoy.testonly_handshaker";

  std::string name() const override { return kFactoryName; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return ProtobufTypes::MessagePtr{new Protobuf::StringValue()};
  }

  Ssl::HandshakerFactoryCb
  createHandshakerCb(const Protobuf::Message& message, Ssl::HandshakerFactoryContext& context,
                     ProtobufMessage::ValidationVisitor& validation_visitor) override {
    if (handshaker_cb_) {
      handshaker_cb_(message, context, validation_visitor);
    }

    // The default HandshakerImpl doesn't take a config or use the HandshakerFactoryContext.
    return [](bssl::UniquePtr<SSL> ssl, int ssl_extended_socket_info_index,
              Ssl::HandshakeCallbacks* handshake_callbacks) {
      return std::make_shared<SslHandshakerImpl>(std::move(ssl), ssl_extended_socket_info_index,
                                                 handshake_callbacks);
    };
  }

  Ssl::SslCtxCb sslctxCb(Ssl::HandshakerFactoryContext& handshaker_factory_context) const override {
    // Get process object, cast to custom process object, and return custom
    // callback.
    return CustomProcessObjectForTest::get(handshaker_factory_context.api().processContext())
        ->getSslCtxCb();
  }

  CreateHandshakerHook handshaker_cb_;
};

class HandshakerFactoryTest : public testing::Test {
protected:
  HandshakerFactoryTest()
      : context_manager_(std::make_unique<Extensions::TransportSockets::Tls::ContextManagerImpl>(
            server_factory_context_)),
        registered_factory_(handshaker_factory_) {
    // UpstreamTlsContext proto expects to use the newly-registered handshaker.
    envoy::config::core::v3::TypedExtensionConfig* custom_handshaker =
        tls_context_.mutable_common_tls_context()->mutable_custom_handshaker();
    custom_handshaker->set_name(HandshakerFactoryImplForTest::kFactoryName);
    std::ignore = custom_handshaker->mutable_typed_config()->PackFrom(Protobuf::StringValue());
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  Stats::IsolatedStoreImpl stats_store_{server_factory_context_.serverScope().symbolTable()};
  std::unique_ptr<Extensions::TransportSockets::Tls::ContextManagerImpl> context_manager_;
  HandshakerFactoryImplForTest handshaker_factory_;
  Registry::InjectFactory<Ssl::HandshakerFactory> registered_factory_;
  envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context_;
};

TEST_F(HandshakerFactoryTest, SetMockFunctionCb) {
  MockFunction<void(SSL_CTX*)> cb;
  EXPECT_CALL(cb, Call);

  CustomProcessObjectForTest custom_process_object_for_test(cb.AsStdFunction());
  auto process_context_impl = std::make_unique<Envoy::ProcessContextImpl>(
      static_cast<Envoy::ProcessObject&>(custom_process_object_for_test));

  NiceMock<Server::Configuration::MockTransportSocketFactoryContext> mock_factory_ctx;
  EXPECT_CALL(mock_factory_ctx.server_context_.api_, processContext())
      .WillRepeatedly(Return(ProcessContextOptRef(*process_context_impl)));

  auto socket_factory = *Extensions::TransportSockets::Tls::ClientSslSocketFactory::create(
      /*config=*/
      *Extensions::TransportSockets::Tls::ClientContextConfigImpl::create(tls_context_,
                                                                          mock_factory_ctx),
      *context_manager_, *stats_store_.rootScope());

  std::unique_ptr<Network::TransportSocket> socket =
      socket_factory->createTransportSocket(nullptr, nullptr);

  SSL_CTX* ssl_ctx = extractSslCtx(socket.get());

  // Compare to the next test, where our custom `sslctxcb` reaches in and sets
  // this option.
  EXPECT_FALSE(SSL_CTX_get_options(ssl_ctx) & SSL_OP_NO_TLSv1);
}

TEST_F(HandshakerFactoryTest, SetSpecificSslCtxOption) {
  CustomProcessObjectForTest custom_process_object_for_test(
      /*cb=*/[](SSL_CTX* ssl_ctx) { SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_TLSv1); });
  auto process_context_impl = std::make_unique<Envoy::ProcessContextImpl>(
      static_cast<Envoy::ProcessObject&>(custom_process_object_for_test));

  NiceMock<Server::Configuration::MockTransportSocketFactoryContext> mock_factory_ctx;
  EXPECT_CALL(mock_factory_ctx.server_context_.api_, processContext())
      .WillRepeatedly(Return(ProcessContextOptRef(*process_context_impl)));

  auto socket_factory = *Extensions::TransportSockets::Tls::ClientSslSocketFactory::create(
      /*config=*/
      *Extensions::TransportSockets::Tls::ClientContextConfigImpl::create(tls_context_,
                                                                          mock_factory_ctx),
      *context_manager_, *stats_store_.rootScope());

  std::unique_ptr<Network::TransportSocket> socket =
      socket_factory->createTransportSocket(nullptr, nullptr);

  SSL_CTX* ssl_ctx = extractSslCtx(socket.get());

  // Compare to the previous test, where our mock `sslctxcb` is called, but does
  // not set this option.
  EXPECT_TRUE(SSL_CTX_get_options(ssl_ctx) & SSL_OP_NO_TLSv1);
}

TEST_F(HandshakerFactoryTest, HandshakerContextProvidesObjectsFromParentContext) {
  CustomProcessObjectForTest custom_process_object_for_test(
      /*cb=*/[](SSL_CTX* ssl_ctx) { SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_TLSv1); });
  auto process_context_impl = std::make_unique<Envoy::ProcessContextImpl>(
      static_cast<Envoy::ProcessObject&>(custom_process_object_for_test));

  NiceMock<Server::Configuration::MockTransportSocketFactoryContext> mock_factory_ctx;
  EXPECT_CALL(mock_factory_ctx.server_context_.api_, processContext())
      .WillRepeatedly(Return(ProcessContextOptRef(*process_context_impl)));

  MockFunction<HandshakerFactoryImplForTest::CreateHandshakerHook> mock_factory_cb;
  handshaker_factory_.handshaker_cb_ = mock_factory_cb.AsStdFunction();

  EXPECT_CALL(mock_factory_cb, Call)
      .WillOnce(WithArg<1>([&](Ssl::HandshakerFactoryContext& context) {
        // Check that the objects available via the context are the same ones
        // provided to the parent context.
        EXPECT_THAT(context.api(), Ref(mock_factory_ctx.server_context_.api_));
        EXPECT_THAT(context.options(), Ref(mock_factory_ctx.server_context_.options_));
        EXPECT_THAT(context.lifecycleNotifier(),
                    Ref(mock_factory_ctx.server_context_.lifecycle_notifier_));
      }));

  auto socket_factory = *Extensions::TransportSockets::Tls::ClientSslSocketFactory::create(
      /*config=*/
      *Extensions::TransportSockets::Tls::ClientContextConfigImpl::create(tls_context_,
                                                                          mock_factory_ctx),
      *context_manager_, *stats_store_.rootScope());

  std::unique_ptr<Network::TransportSocket> socket =
      socket_factory->createTransportSocket(nullptr, nullptr);
}

class HandshakerFactoryImplForDownstreamTest
    : public Extensions::TransportSockets::Tls::HandshakerFactoryImpl {
public:
  using CreateHandshakerHook =
      std::function<void(const Protobuf::Message&, Ssl::HandshakerFactoryContext&,
                         ProtobufMessage::ValidationVisitor&)>;

  static constexpr char kFactoryName[] = "envoy.testonly_downstream_handshaker";

  std::string name() const override { return kFactoryName; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return ProtobufTypes::MessagePtr{new Protobuf::BoolValue()};
  }

  Ssl::HandshakerFactoryCb
  createHandshakerCb(const Protobuf::Message& message, Ssl::HandshakerFactoryContext& context,
                     ProtobufMessage::ValidationVisitor& validation_visitor) override {
    if (handshaker_cb_) {
      handshaker_cb_(message, context, validation_visitor);
    }

    // The default HandshakerImpl doesn't take a config or use the HandshakerFactoryContext.
    return [](bssl::UniquePtr<SSL> ssl, int ssl_extended_socket_info_index,
              Ssl::HandshakeCallbacks* handshake_callbacks) {
      return std::make_shared<SslHandshakerImpl>(std::move(ssl), ssl_extended_socket_info_index,
                                                 handshake_callbacks);
    };
  }

  Ssl::SslCtxCb sslctxCb(Ssl::HandshakerFactoryContext& handshaker_factory_context) const override {
    // Get process object, cast to custom process object, and return custom
    // callback.
    return CustomProcessObjectForTest::get(handshaker_factory_context.api().processContext())
        ->getSslCtxCb();
  }

  Ssl::HandshakerCapabilities capabilities() const override { return capabilities_; }

  void setCapabilities(Ssl::HandshakerCapabilities cap) { capabilities_ = cap; }

  CreateHandshakerHook handshaker_cb_;
  Ssl::HandshakerCapabilities capabilities_;
};
class HandshakerFactoryDownstreamTest : public testing::Test {
protected:
  HandshakerFactoryDownstreamTest()
      : context_manager_(std::make_unique<Extensions::TransportSockets::Tls::ContextManagerImpl>(
            server_factory_context_)) {}

  // Helper for downcasting a socket to a test socket so we can examine its
  // SSL_CTX.
  SSL_CTX* extractSslCtx(Network::TransportSocket* socket) {
    SslSocket* ssl_socket = dynamic_cast<SslSocket*>(socket);
    SSL* ssl = ssl_socket->rawSslForTest();
    return SSL_get_SSL_CTX(ssl);
  }

  // Configures tls_context_ with the test handshaker and one certificate.
  void useHandshakerWithCertificate() {
    envoy::config::core::v3::TypedExtensionConfig* custom_handshaker =
        tls_context_.mutable_common_tls_context()->mutable_custom_handshaker();
    custom_handshaker->set_name(HandshakerFactoryImplForDownstreamTest::kFactoryName);
    std::ignore = custom_handshaker->mutable_typed_config()->PackFrom(Protobuf::BoolValue());
    auto* tls_certificate = tls_context_.mutable_common_tls_context()->add_tls_certificates();
    tls_certificate->mutable_certificate_chain()->set_inline_bytes(
        TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
            "{{ test_rundir }}/test/common/tls/test_data/selfsigned_cert.pem")));
    tls_certificate->mutable_private_key()->set_inline_bytes(
        TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
            "{{ test_rundir }}/test/common/tls/test_data/selfsigned_key.pem")));
  }

  // Returns whether a server context created from tls_context_, with `sslctx_cb` as the
  // handshaker's SSL_CTX callback, builds credentials.
  bool buildsCredentials(Ssl::SslCtxCb sslctx_cb) {
    CustomProcessObjectForTest custom_process_object_for_test(std::move(sslctx_cb));
    auto process_context_impl = std::make_unique<Envoy::ProcessContextImpl>(
        static_cast<Envoy::ProcessObject&>(custom_process_object_for_test));
    NiceMock<Server::Configuration::MockTransportSocketFactoryContext> mock_factory_ctx;
    EXPECT_CALL(mock_factory_ctx.server_context_.api_, processContext())
        .WillRepeatedly(Return(ProcessContextOptRef(*process_context_impl)));
    auto server_context_config =
        *Extensions::TransportSockets::Tls::ServerContextConfigImpl::create(
            tls_context_, mock_factory_ctx, {}, false);
    Ssl::ServerContextSharedPtr server_context = *context_manager_->createSslServerContext(
        *stats_store_.rootScope(), *server_context_config, nullptr);
    return dynamic_cast<ServerContextImpl&>(*server_context).getTlsContexts().front().credential_ !=
           nullptr;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  Stats::IsolatedStoreImpl stats_store_{server_factory_context_.serverScope().symbolTable()};
  std::unique_ptr<Extensions::TransportSockets::Tls::ContextManagerImpl> context_manager_;
  envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context_;
  Ssl::HandshakerCapabilities capabilities_;
};

// TlsCertificate messages can be empty when handshaker provides certificates.
TEST_F(HandshakerFactoryDownstreamTest, ServerHandshakerProvidesCertificates) {
  HandshakerFactoryImplForDownstreamTest handshaker_factory;
  Ssl::HandshakerCapabilities cap;
  cap.provides_certificates = true;
  handshaker_factory.setCapabilities(cap);
  Registry::InjectFactory<Ssl::HandshakerFactory> registered_factory(handshaker_factory);

  // DownstreamTlsContext proto expects to use the newly-registered handshaker.
  envoy::config::core::v3::TypedExtensionConfig* custom_handshaker =
      tls_context_.mutable_common_tls_context()->mutable_custom_handshaker();
  custom_handshaker->set_name(HandshakerFactoryImplForDownstreamTest::kFactoryName);
  std::ignore = custom_handshaker->mutable_typed_config()->PackFrom(Protobuf::BoolValue());

  CustomProcessObjectForTest custom_process_object_for_test(
      /*cb=*/[](SSL_CTX* ssl_ctx) { SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_TLSv1); });
  auto process_context_impl = std::make_unique<Envoy::ProcessContextImpl>(
      static_cast<Envoy::ProcessObject&>(custom_process_object_for_test));

  NiceMock<Server::Configuration::MockTransportSocketFactoryContext> mock_factory_ctx;
  EXPECT_CALL(mock_factory_ctx.server_context_.api_, processContext())
      .WillRepeatedly(Return(ProcessContextOptRef(*process_context_impl)));

  auto server_context_config = *Extensions::TransportSockets::Tls::ServerContextConfigImpl::create(
      tls_context_, mock_factory_ctx, {}, false);
  EXPECT_TRUE(server_context_config->isReady());
  EXPECT_NO_THROW(*context_manager_->createSslServerContext(*stats_store_.rootScope(),
                                                            *server_context_config, nullptr));
}

// A handshaker that provides the signature algorithms keeps its context from building credentials,
// which sign with the TLS library's default signature algorithms.
TEST_F(HandshakerFactoryDownstreamTest, ServerHandshakerProvidingSigalgsGetsNoCredentials) {
  HandshakerFactoryImplForDownstreamTest handshaker_factory;
  Registry::InjectFactory<Ssl::HandshakerFactory> registered_factory(handshaker_factory);
  useHandshakerWithCertificate();

  for (const bool provides_sigalgs : {false, true}) {
    SCOPED_TRACE(provides_sigalgs);
    Ssl::HandshakerCapabilities capabilities;
    capabilities.provides_sigalgs = provides_sigalgs;
    handshaker_factory.setCapabilities(capabilities);
    EXPECT_EQ(!provides_sigalgs, buildsCredentials(/*sslctx_cb=*/nullptr));
  }
}

// A handshaker that configures the SSL_CTX keeps its context from building credentials, which don't
// inherit what it sets on the SSL_CTX's certificate, such as a private key method or an OCSP
// response.
TEST_F(HandshakerFactoryDownstreamTest, ServerHandshakerConfiguringSslCtxGetsNoCredentials) {
  HandshakerFactoryImplForDownstreamTest handshaker_factory;
  Registry::InjectFactory<Ssl::HandshakerFactory> registered_factory(handshaker_factory);
  useHandshakerWithCertificate();

  EXPECT_TRUE(buildsCredentials(/*sslctx_cb=*/nullptr));
  EXPECT_FALSE(buildsCredentials(/*sslctx_cb=*/[](SSL_CTX*) {}));
}

} // namespace
} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
