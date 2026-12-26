#include <string>

#include "envoy/registry/registry.h"
#include "envoy/ssl/handshaker.h"

#include "source/extensions/transport_sockets/tls/cert_selectors/default_selector/config.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace CertificateSelectors {
namespace DefaultSelector {
namespace {

// The config factory of the default selector is registered under its name and its config type.
TEST(DefaultSelectorConfigTest, Registered) {
  using FactoryRegistry = Registry::FactoryRegistry<Ssl::TlsCertificateSelectorConfigFactory>;
  const std::string config_type =
      "envoy.extensions.transport_sockets.tls.cert_selectors.default_selector.v3.Config";
  Ssl::TlsCertificateSelectorConfigFactory* factory =
      FactoryRegistry::getFactory("envoy.tls.certificate_selectors.default");
  ASSERT_NE(factory, nullptr);
  EXPECT_EQ(factory, FactoryRegistry::getFactoryByType(config_type));
  EXPECT_EQ(factory->createEmptyConfigProto()->GetDescriptor()->full_name(), config_type);
}

} // namespace
} // namespace DefaultSelector
} // namespace CertificateSelectors
} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
