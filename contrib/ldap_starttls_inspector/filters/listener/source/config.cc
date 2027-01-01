#include "contrib/ldap_starttls_inspector/filters/listener/source/config.h"

#include <string>

#include "envoy/registry/registry.h"
#include "envoy/server/filter_config.h"

#include "source/common/protobuf/message_validator_impl.h"

#include "contrib/envoy/extensions/filters/listener/ldap_starttls_inspector/v3alpha/ldap_starttls_inspector.pb.h"
#include "contrib/envoy/extensions/filters/listener/ldap_starttls_inspector/v3alpha/ldap_starttls_inspector.pb.validate.h"
#include "contrib/ldap_starttls_inspector/filters/listener/source/ldap_starttls_inspector.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace LdapStartTlsInspector {

Network::ListenerFilterFactoryCb
LdapStartTlsInspectorConfigFactory::createListenerFilterFactoryFromProto(
    const Protobuf::Message& message,
    const Network::ListenerFilterMatcherSharedPtr& listener_filter_matcher,
    Server::Configuration::ListenerFactoryContext& context) {

  // Downcast it to the LDAP StartTLS inspector config.
  const auto& proto_config = MessageUtil::downcastAndValidate<
      const envoy::extensions::filters::listener::ldap_starttls_inspector::v3alpha::
          LdapStartTlsInspector&>(message, context.messageValidationVisitor());

  ConfigSharedPtr config = std::make_shared<Config>(context.scope(), proto_config);

  return [listener_filter_matcher, config](Network::ListenerFilterManager& filter_manager) -> void {
    filter_manager.addAcceptFilter(listener_filter_matcher, std::make_unique<Filter>(config));
  };
}

ProtobufTypes::MessagePtr LdapStartTlsInspectorConfigFactory::createEmptyConfigProto() {
  return std::make_unique<envoy::extensions::filters::listener::ldap_starttls_inspector::v3alpha::
                              LdapStartTlsInspector>();
}

std::string LdapStartTlsInspectorConfigFactory::name() const {
  return "envoy.filters.listener.ldap_starttls_inspector";
}

/**
 * Static registration for the LDAP StartTLS inspector filter. @see RegisterFactory.
 */
REGISTER_FACTORY(LdapStartTlsInspectorConfigFactory,
                 Server::Configuration::NamedListenerFilterConfigFactory){
    "envoy.listener.ldap_starttls_inspector"};

} // namespace LdapStartTlsInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy
