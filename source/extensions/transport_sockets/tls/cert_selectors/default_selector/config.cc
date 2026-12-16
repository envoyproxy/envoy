#include "source/extensions/transport_sockets/tls/cert_selectors/default_selector/config.h"

#include "envoy/extensions/transport_sockets/tls/cert_selectors/default_selector/v3/default_selector.pb.validate.h"

#include "source/common/protobuf/utility.h"

#include "absl/algorithm/container.h"
#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace Tls {
namespace CertificateSelectors {
namespace DefaultSelector {

absl::StatusOr<Ssl::TlsCertificateSelectorFactoryPtr>
DefaultTlsCertificateSelectorConfigFactory::createTlsCertificateSelectorFactory(
    const Protobuf::Message& proto_config,
    Server::Configuration::GenericFactoryContext& factory_context,
    const Ssl::ServerContextConfig& tls_config, bool) {
  const auto& selector_config =
      MessageUtil::downcastAndValidate<const DefaultTlsCertificateSelectorConfig&>(
          proto_config, factory_context.messageValidationVisitor());
  KeyTypePriority key_type_priority;
  for (const int key_type : selector_config.key_type_priority()) {
    const auto typed_key_type = static_cast<DefaultTlsCertificateSelectorConfig::KeyType>(key_type);
    if (absl::c_linear_search(key_type_priority, typed_key_type)) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Key type ", DefaultTlsCertificateSelectorConfig::KeyType_Name(typed_key_type),
          " is listed more than once in key_type_priority"));
    }
    key_type_priority.push_back(typed_key_type);
  }
  return std::make_unique<DefaultTlsCertificateSelectorFactory>(tls_config,
                                                                std::move(key_type_priority));
}

REGISTER_FACTORY(DefaultTlsCertificateSelectorConfigFactory,
                 Ssl::TlsCertificateSelectorConfigFactory);

} // namespace DefaultSelector
} // namespace CertificateSelectors
} // namespace Tls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
