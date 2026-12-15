#include "envoy/registry/registry.h"
#include "envoy/ssl/handshaker.h"

#include "source/common/tls/default_tls_certificate_selector.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace CertificateSelectors {
namespace DefaultSelector {

REGISTER_FACTORY(TlsCertificateSelectorConfigFactoryImpl, Ssl::TlsCertificateSelectorConfigFactory);

} // namespace DefaultSelector
} // namespace CertificateSelectors
} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
