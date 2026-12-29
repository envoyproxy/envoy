#pragma once

namespace Envoy {
namespace Config {

/**
 * Status enum for the result of an attempted on-demand discovery of a resource (a cluster, a
 * virtual host, a scope, ...).
 */
enum class OnDemandDiscoveryStatus {
  /**
   * The discovery process timed out. This means that we haven't yet received any reply from
   * the management server about it.
   */
  Timeout,
  /**
   * The discovery process has concluded and there is no such resource.
   */
  Missing,
  /**
   * The resource was found and is currently available.
   */
  Available,
};

} // namespace Config
} // namespace Envoy
