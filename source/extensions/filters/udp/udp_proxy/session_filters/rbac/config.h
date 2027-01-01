#pragma once

#include "envoy/extensions/filters/udp/udp_proxy/session/rbac/v3/rbac.pb.h"
#include "envoy/extensions/filters/udp/udp_proxy/session/rbac/v3/rbac.pb.validate.h"

#include "source/extensions/filters/udp/udp_proxy/session_filters/factory_base.h"

namespace Envoy {
namespace Extensions {
namespace UdpFilters {
namespace UdpProxy {
namespace SessionFilters {
namespace RBACFilter {

using RbacConfig = envoy::extensions::filters::udp::udp_proxy::session::rbac::v3::RBAC;

/**
 * Config registration for the UDP session RBAC filter. @see NamedUdpSessionFilterConfigFactory.
 */
class RoleBasedAccessControlFilterConfigFactory : public FactoryBase<RbacConfig> {
public:
  RoleBasedAccessControlFilterConfigFactory();

private:
  FilterFactoryCb
  createFilterFactoryFromProtoTyped(const RbacConfig& proto_config,
                                    Server::Configuration::FactoryContext& context) override;
};

} // namespace RBACFilter
} // namespace SessionFilters
} // namespace UdpProxy
} // namespace UdpFilters
} // namespace Extensions
} // namespace Envoy
