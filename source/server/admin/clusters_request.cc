#include "source/server/admin/clusters_request.h"

#include <utility>

#include "source/common/common/macros.h"
#include "source/server/admin/clusters_handler.h"

#include "re2/re2.h"

namespace Envoy {
namespace Server {

ClustersRequest::ClustersRequest(const Upstream::ClusterManager& cluster_manager,
                                 std::optional<std::string> filter, uint64_t chunk_size)
    : cluster_manager_(cluster_manager), filter_(std::move(filter)), chunk_size_(chunk_size) {}

Http::Code ClustersRequest::start(Http::ResponseHeaderMap&) {
  std::optional<re2::RE2> re2_filter;
  if (filter_.has_value() && !filter_->empty()) {
    re2::RE2::Options options;
    options.set_log_errors(false);
    re2_filter.emplace(*filter_, options);
    if (!re2_filter->ok()) {
      response_.add("Invalid re2 regex");
      return Http::Code::BadRequest;
    }
  }

  // TODO(mattklein123): Add ability to see warming clusters in admin output.
  const auto all_clusters = cluster_manager_.clusters();
  for (const auto& [name, cluster_ref] : all_clusters.active_clusters_) {
    UNREFERENCED_PARAMETER(cluster_ref);
    if (!re2_filter.has_value() || re2::RE2::PartialMatch(name, *re2_filter)) {
      cluster_names_.push_back(name);
    }
  }
  return Http::Code::OK;
}

bool ClustersRequest::nextChunk(Buffer::Instance& response) {
  // Send the error message, if start() left one.
  response.move(response_);

  // The caller may not have drained the previous chunk, so only count what is added here.
  const uint64_t starting_length = response.length();

  while (next_cluster_ < cluster_names_.size() &&
         response.length() - starting_length < chunk_size_) {
    const auto cluster = cluster_manager_.getActiveCluster(cluster_names_[next_cluster_]);
    ++next_cluster_;
    // The cluster may have been removed since start().
    if (cluster.has_value()) {
      ClustersHandler::writeClusterAsText(*cluster, response);
    }
  }

  return next_cluster_ < cluster_names_.size();
}

} // namespace Server
} // namespace Envoy
