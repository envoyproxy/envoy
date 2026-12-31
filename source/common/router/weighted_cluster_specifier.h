#pragma once

#include <cstdint>
#include <memory>

#include "envoy/router/cluster_specifier_plugin.h"

#include "source/common/common/regex.h"
#include "source/common/router/delegating_route_impl.h"
#include "source/common/router/header_parser.h"
#include "source/common/router/metadatamatchcriteria_impl.h"
#include "source/common/router/per_filter_config.h"

namespace Envoy {
namespace Router {

using WeightedClusterProto = envoy::config::route::v3::WeightedCluster;
using ClusterWeightProto = envoy::config::route::v3::WeightedCluster::ClusterWeight;

class WeightedClusterEntry;
class WeightedClusterSpecifierPlugin;

/**
 * Narrow view of the route that owns the weighted clusters. It lets a weighted cluster entry run
 * the route's request header finalization and then apply its own path rewrite.
 */
class PrePathRewriteFinalizer {
public:
  virtual ~PrePathRewriteFinalizer() = default;

  /**
   * Does everything RouteEntry::finalizeRequestHeaders() does except for the path rewrite.
   */
  virtual void finalizeRequestHeadersBeforePathRewrite(Http::RequestHeaderMap& headers,
                                                       const Formatter::Context& context,
                                                       const StreamInfo::StreamInfo& stream_info,
                                                       bool keep_original_host) const PURE;
};

/**
 * @return the name of the weighted cluster or, if it has none, its cluster header, for use in error
 * messages.
 */
const std::string& weightedClusterDisplayName(const ClusterWeightProto& cluster);

struct WeightedClustersConfigEntry {
public:
  static absl::StatusOr<std::shared_ptr<WeightedClustersConfigEntry>>
  create(const ClusterWeightProto& cluster, uint64_t index,
         const MetadataMatchCriteria* parent_metadata_match, absl::string_view runtime_key_prefix,
         Server::Configuration::ServerFactoryContext& context, Init::Manager& init_manager);

  uint64_t clusterWeight(Runtime::Loader& loader) const {
    return runtime_key_.empty() ? cluster_weight_
                                : loader.snapshot().getInteger(runtime_key_, cluster_weight_);
  }
  uint64_t clusterWeight() const { return cluster_weight_; }
  uint64_t clusterIndex() const { return cluster_index_; }

private:
  friend class WeightedClusterEntry;
  friend class WeightedClusterSpecifierPlugin;

  struct PathRewrite {
    // Null for a prefix rewrite.
    Regex::CompiledMatcherPtr regex_;
    std::string replacement_;
  };

  WeightedClustersConfigEntry(const ClusterWeightProto& cluster, uint64_t index,
                              const MetadataMatchCriteria* parent_metadata_match,
                              absl::string_view runtime_key_prefix,
                              Server::Configuration::ServerFactoryContext& context,
                              Init::Manager& init_manager,
                              std::unique_ptr<const PathRewrite> path_rewrite);

  const std::string runtime_key_;
  const uint64_t cluster_weight_{};
  const uint64_t cluster_index_{};
  MetadataMatchCriteriaConstPtr cluster_metadata_match_criteria_;
  HeaderParserPtr request_headers_parser_;
  HeaderParserPtr response_headers_parser_;
  std::unique_ptr<PerFilterConfigs> per_filter_configs_;
  const std::unique_ptr<const PathRewrite> path_rewrite_;
  const std::string host_rewrite_;
  const std::string cluster_name_;
  const Http::LowerCaseString cluster_header_name_;
};

using WeightedClustersConfigEntryConstSharedPtr =
    std::shared_ptr<const WeightedClustersConfigEntry>;

class WeightedClusterSpecifierPlugin
    : public ClusterSpecifierPlugin,
      public Logger::Loggable<Logger::Id::router>,
      public std::enable_shared_from_this<WeightedClusterSpecifierPlugin> {
public:
  // The parent_finalizer must be the route that is passed as the parent to route(). That route owns
  // this plugin, and the entries returned by route() keep it alive.
  WeightedClusterSpecifierPlugin(const WeightedClusterProto& weighted_clusters,
                                 const MetadataMatchCriteria* parent_metadata_match,
                                 absl::string_view route_name,
                                 Server::Configuration::ServerFactoryContext& context,
                                 Init::Manager& init_manager,
                                 const PrePathRewriteFinalizer& parent_finalizer,
                                 absl::Status& creation_status);

  RouteConstSharedPtr route(RouteEntryAndRouteConstSharedPtr parent,
                            const Http::RequestHeaderMap& headers, const StreamInfo::StreamInfo&,
                            uint64_t random) const override;

  absl::Status validateClusters(const Upstream::ClusterManager& cm) const override;

private:
  friend class WeightedClusterEntry;

  const PrePathRewriteFinalizer& parent_finalizer_;
  Runtime::Loader& loader_;
  const Http::LowerCaseString random_value_header_;
  const bool use_hash_policy_{};
  std::vector<WeightedClustersConfigEntryConstSharedPtr> weighted_clusters_;
  uint64_t total_cluster_weight_{0};
};

} // namespace Router
} // namespace Envoy
