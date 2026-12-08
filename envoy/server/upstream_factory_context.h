#pragma once

#include "envoy/common/optref.h"
#include "envoy/common/pure.h"
#include "envoy/init/manager.h"
#include "envoy/stats/scope.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Server {
namespace Configuration {

class ServerFactoryContext;

/**
 * FactoryContext for upstream HTTP filters and cluster-scoped extensions.
 */
class UpstreamFactoryContext {
public:
  virtual ~UpstreamFactoryContext() = default;

  /**
   * @return ServerFactoryContext which lifetime is no shorter than the server.
   */
  virtual ServerFactoryContext& serverFactoryContext() PURE;

  /**
   * @return the init manager of the particular context. This can be used for extensions that need
   *         to initialize after cluster manager init but before the server starts listening.
   *         All extensions should register themselves during configuration load. initialize()
   *         will be called on  each registered target after cluster manager init but before the
   *         server starts listening. Once all targets have initialized and invoked their callbacks,
   *         the server will start listening.
   */
  virtual Init::Manager& initManager() PURE;

  /*
   * @return the stats scope of the cluster. This will last as long as the cluster is valid
   * */
  virtual Stats::Scope& scope() PURE;

  /**
   * @return the optional scope that statsPrefix() has already been applied to. Only the filters
   *         that are created with that very stats prefix may be given this scope. See
   *         Server::Configuration::ExtraFactoryContext::stats_prefix_scope.
   */
  virtual OptRef<Stats::Scope> statsPrefixScope() { return {}; }

  /**
   * @return the stats prefix that statsPrefixScope() stands in for.
   */
  virtual absl::string_view statsPrefix() const { return {}; }
};

} // namespace Configuration
} // namespace Server
} // namespace Envoy
