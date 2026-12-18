#pragma once

#include "envoy/common/optref.h"
#include "envoy/config/rbac/v3/rbac.pb.h"
#include "envoy/http/header_map.h"
#include "envoy/network/connection.h"
#include "envoy/server/factory_context.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace RBAC {

class Matcher;
using MatcherConstPtr = std::unique_ptr<const Matcher>;

/**
 * The data an RBAC check reads beyond the stream info's addresses, metadata and filter state. A
 * filter that can't provide some of this data rejects the check at config load.
 */
struct CheckRequirements {
  // The downstream connection, including its TLS session.
  bool connection{true};
  bool request_headers{true};
  // A selected upstream host, e.g. an upstream address in filter state.
  bool upstream_host{true};
};

/**
 *  Matchers describe the rules for matching either a permission action or principal.
 */
class Matcher {
public:
  virtual ~Matcher() = default;

  /**
   * Returns whether or not the permission/principal matches the rules of the matcher.
   *
   * @param connection the downstream connection used to match against, if there is one. Checks
   *                   that read the connection don't match without one.
   * @param headers    the request headers used to match against. An empty map should be used if
   *                   there are none headers available.
   * @param info       the additional information about the action/principal.
   */
  virtual bool matches(OptRef<const Network::Connection> connection,
                       const Envoy::Http::RequestHeaderMap& headers,
                       const StreamInfo::StreamInfo& info) const PURE;

  /**
   * Creates an instance of a matcher based off the rules defined in the Permission config
   * proto message.
   */
  static MatcherConstPtr create(const envoy::config::rbac::v3::Permission& permission,
                                ProtobufMessage::ValidationVisitor& validation_visitor,
                                Server::Configuration::CommonFactoryContext& context);

  /**
   * Creates an instance of a matcher based off the rules defined in the Principal config
   * proto message.
   */
  static MatcherConstPtr create(const envoy::config::rbac::v3::Principal& principal,
                                Server::Configuration::CommonFactoryContext& context);
};

} // namespace RBAC
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
