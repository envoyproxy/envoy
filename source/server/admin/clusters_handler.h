#pragma once

#include "envoy/admin/v3/clusters.pb.h"
#include "envoy/buffer/buffer.h"
#include "envoy/upstream/upstream.h"

namespace Envoy {
namespace Server {

/**
 * A utility to set admin health status from a specified host and health flag.
 *
 * @param healthFlag    The specific health status to be checked.
 * @param host          The target host.
 * @param health_status A proto reference representing the admin health status.
 */
void setHealthFlag(Upstream::Host::HealthFlag flag, const Upstream::Host& host,
                   envoy::admin::v3::HostHealthStatus& health_status);

// Renders a single cluster for the /clusters endpoint. Used by ClustersRequest.
class ClustersHandler {
public:
  // Fills in the status of a single cluster, for the JSON output.
  static void setClusterStatus(const Upstream::Cluster& cluster,
                               envoy::admin::v3::ClusterStatus& cluster_status);

  // Writes the text for a single cluster.
  static void writeClusterAsText(const Upstream::Cluster& cluster, Buffer::Instance& response);

private:
  static void addOutlierInfo(const std::string& cluster_name,
                             const Upstream::Outlier::Detector* outlier_detector,
                             Buffer::Instance& response);
};

} // namespace Server
} // namespace Envoy
