#include "source/extensions/filters/udp/udp_proxy/session_filters/rbac/config.h"

#include "envoy/registry/registry.h"
#include "envoy/server/filter_config.h"

#include "source/extensions/filters/udp/udp_proxy/session_filters/rbac/rbac_filter.h"

namespace Envoy {
namespace Extensions {
namespace UdpFilters {
namespace UdpProxy {
namespace SessionFilters {
namespace RBACFilter {

RoleBasedAccessControlFilterConfigFactory::RoleBasedAccessControlFilterConfigFactory()
    : FactoryBase(std::string(FilterName)) {}

FilterFactoryCb RoleBasedAccessControlFilterConfigFactory::createFilterFactoryFromProtoTyped(
    const RbacConfig& proto_config, Server::Configuration::FactoryContext& context) {
  RoleBasedAccessControlFilterConfigSharedPtr config =
      std::make_shared<RoleBasedAccessControlFilterConfig>(proto_config, context.scope(),
                                                           context.serverFactoryContext(),
                                                           context.messageValidationVisitor());

  return [config](Network::UdpSessionFilterChainFactoryCallbacks& callbacks) -> void {
    callbacks.addReadFilter(std::make_shared<RoleBasedAccessControlFilter>(config));
  };
}

/**
 * Static registration for the UDP session RBAC filter. @see RegisterFactory.
 */
REGISTER_FACTORY(RoleBasedAccessControlFilterConfigFactory, NamedUdpSessionFilterConfigFactory);

} // namespace RBACFilter
} // namespace SessionFilters
} // namespace UdpProxy
} // namespace UdpFilters
} // namespace Extensions
} // namespace Envoy
