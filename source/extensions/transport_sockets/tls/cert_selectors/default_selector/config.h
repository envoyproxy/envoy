#pragma once

#include <memory>
#include <string>

#include "envoy/extensions/transport_sockets/tls/cert_selectors/default_selector/v3/default_selector.pb.h"
#include "envoy/registry/registry.h"
#include "envoy/ssl/handshaker.h"

#include "source/common/tls/default_tls_certificate_selector.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace CertificateSelectors {
namespace DefaultSelector {

// The config factory of the default TLS certificate selector, for configuring it as a custom TLS
// certificate selector. Without a configured selector, the default selector is used with its
// default configuration.
class DefaultTlsCertificateSelectorConfigFactory : public Ssl::TlsCertificateSelectorConfigFactory {
public:
  absl::StatusOr<Ssl::TlsCertificateSelectorFactoryPtr>
  createTlsCertificateSelectorFactory(const Protobuf::Message& proto_config,
                                      Server::Configuration::GenericFactoryContext& factory_context,
                                      const Ssl::ServerContextConfig& tls_config,
                                      bool for_quic) override;

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<DefaultTlsCertificateSelectorConfig>();
  }

  std::string name() const override { return "envoy.tls.certificate_selectors.default"; }
};

DECLARE_FACTORY(DefaultTlsCertificateSelectorConfigFactory);

} // namespace DefaultSelector
} // namespace CertificateSelectors
} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
