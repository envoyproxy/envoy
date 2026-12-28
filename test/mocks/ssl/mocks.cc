#include "mocks.h"

#include "source/common/tls/context_impl.h"

using testing::_;

namespace Envoy {
namespace Ssl {

MockContextManager::MockContextManager() {
  ON_CALL(*this, createSslClientContext(_, _)).WillByDefault(testing::Return(nullptr));
  ON_CALL(*this, createSslServerContext(_, _, _)).WillByDefault(testing::Return(nullptr));
}
MockContextManager::~MockContextManager() = default;

MockConnectionInfo::MockConnectionInfo() = default;
MockConnectionInfo::~MockConnectionInfo() = default;

MockClientContext::MockClientContext() : default_tls_context_(std::make_unique<TlsContext>()) {
  ON_CALL(*this, getTlsContext()).WillByDefault(testing::ReturnRef(*default_tls_context_));
}
MockClientContext::~MockClientContext() = default;

MockClientContextConfig::MockClientContextConfig() {
  capabilities_.provides_ciphers_and_curves = true;
  capabilities_.provides_sigalgs = true;

  ON_CALL(*this, serverNameIndication()).WillByDefault(testing::ReturnRef(sni_));
  ON_CALL(*this, cipherSuites()).WillByDefault(testing::ReturnRef(ciphers_));
  ON_CALL(*this, tls13CipherSuites()).WillByDefault(testing::ReturnRefOfCopy(std::string()));
  ON_CALL(*this, ecdhCurves()).WillByDefault(testing::ReturnRef(curves_));
  ON_CALL(*this, minProtocolVersion()).WillByDefault(testing::Return(0));
  ON_CALL(*this, maxProtocolVersion()).WillByDefault(testing::Return(0));
  ON_CALL(*this, maxSendFragment()).WillByDefault(testing::Return(std::nullopt));
  ON_CALL(*this, capabilities()).WillByDefault(testing::Return(capabilities_));
  ON_CALL(*this, alpnProtocols()).WillByDefault(testing::ReturnRef(alpn_));
  ON_CALL(*this, signatureAlgorithms()).WillByDefault(testing::ReturnRef(sigalgs_));
  ON_CALL(*this, clientSignatureAlgorithms())
      .WillByDefault(testing::ReturnRefOfCopy(std::string()));
  ON_CALL(*this, tlsKeyLogLocal()).WillByDefault(testing::ReturnRef(iplist_));
  ON_CALL(*this, tlsKeyLogRemote()).WillByDefault(testing::ReturnRef(iplist_));
  ON_CALL(*this, tlsKeyLogPath()).WillByDefault(testing::ReturnRef(path_));
  ON_CALL(*this, compliancePolicy()).WillByDefault(testing::Return(std::nullopt));
  ON_CALL(*this, certificateCompression())
      .WillByDefault(testing::ReturnRef(certificate_compression_));
}
MockClientContextConfig::~MockClientContextConfig() = default;

MockServerContextConfig::MockServerContextConfig() {
  capabilities_.provides_ciphers_and_curves = true;
  capabilities_.provides_sigalgs = true;

  ON_CALL(*this, cipherSuites()).WillByDefault(testing::ReturnRef(ciphers_));
  ON_CALL(*this, tls13CipherSuites()).WillByDefault(testing::ReturnRefOfCopy(std::string()));
  ON_CALL(*this, ecdhCurves()).WillByDefault(testing::ReturnRef(curves_));
  ON_CALL(*this, minProtocolVersion()).WillByDefault(testing::Return(0));
  ON_CALL(*this, maxProtocolVersion()).WillByDefault(testing::Return(0));
  ON_CALL(*this, maxSendFragment()).WillByDefault(testing::Return(std::nullopt));
  ON_CALL(*this, capabilities()).WillByDefault(testing::Return(capabilities_));
  ON_CALL(*this, alpnProtocols()).WillByDefault(testing::ReturnRef(alpn_));
  ON_CALL(*this, signatureAlgorithms()).WillByDefault(testing::ReturnRef(sigalgs_));
  ON_CALL(*this, clientSignatureAlgorithms())
      .WillByDefault(testing::ReturnRefOfCopy(std::string()));
  ON_CALL(*this, sessionTicketKeys()).WillByDefault(testing::ReturnRef(ticket_keys_));
  ON_CALL(*this, tlsKeyLogLocal()).WillByDefault(testing::ReturnRef(iplist_));
  ON_CALL(*this, tlsKeyLogRemote()).WillByDefault(testing::ReturnRef(iplist_));
  ON_CALL(*this, tlsKeyLogPath()).WillByDefault(testing::ReturnRef(path_));
  ON_CALL(*this, compliancePolicy()).WillByDefault(testing::Return(std::nullopt));
  ON_CALL(*this, certificateCompression())
      .WillByDefault(testing::ReturnRef(certificate_compression_));
  ON_CALL(*this, serverNames()).WillByDefault(testing::ReturnRef(server_names_));
}
MockServerContextConfig::~MockServerContextConfig() = default;

MockPrivateKeyMethodManager::MockPrivateKeyMethodManager() = default;
MockPrivateKeyMethodManager::~MockPrivateKeyMethodManager() = default;

MockPrivateKeyMethodProvider::MockPrivateKeyMethodProvider() = default;
MockPrivateKeyMethodProvider::~MockPrivateKeyMethodProvider() = default;

} // namespace Ssl
} // namespace Envoy
